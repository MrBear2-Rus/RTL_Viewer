#include "graph_edit/u2_behaviour_guard.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json refusal = {{"code", code}, {"message", message}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) refusal[item.key()] = item.value();
    }
    return {{"schema", kBehaviourSchema}, {"ok", false}, {"refusal", refusal}};
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

bool IsSequential(const std::string& type) {
    return type.rfind("$d", 0) == 0 || type == "$sr";
}

bool IsLatch(const std::string& type) {
    return type == "$dlatch" || type.rfind("$dlatch", 0) == 0 ||
           type.rfind("$sr", 0) == 0;
}

bool IsMemory(const std::string& type) { return type.rfind("$mem", 0) == 0; }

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

// owner id -> the net ids its connections touch, and net id -> owners.
struct Wiring {
    std::map<std::string, std::vector<std::string>> owners_of_net;
    std::map<std::string, std::vector<std::string>> nets_of_owner;
};

Wiring Build(const Json& graph, const std::string& def_id) {
    Wiring wiring;
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::string owner = connection.value("owner", "");
        for (const auto& net : NetsOf(connection)) {
            wiring.owners_of_net[net].push_back(owner);
            wiring.nets_of_owner[owner].push_back(net);
        }
    }
    return wiring;
}

const Json* FindCell(const Json& graph, const std::string& id) {
    // Iterate the stored table by reference: `value()` returns a temporary and the
    // returned pointer would outlive it (this is the fourth time this pitfall bit, so
    // it is spelled out here too).
    if (!graph.contains("cells") || !graph["cells"].is_array()) return nullptr;
    for (const auto& cell : graph["cells"]) {
        if (!cell.is_object()) continue;
        if (cell.value("id", "") == id) return &cell;
    }
    return nullptr;
}

// Every cell reachable from `start` by walking nets in both directions.
std::vector<const Json*> Cone(const Json& graph, const std::string& def_id,
                              const std::string& start) {
    const Wiring wiring = Build(graph, def_id);
    std::set<std::string> seen_owners{start};
    std::set<std::string> seen_nets;
    std::deque<std::string> frontier{start};
    std::vector<const Json*> reached;
    while (!frontier.empty()) {
        const std::string owner = frontier.front();
        frontier.pop_front();
        const auto nets = wiring.nets_of_owner.find(owner);
        if (nets == wiring.nets_of_owner.end()) continue;
        for (const auto& net : nets->second) {
            if (!seen_nets.insert(net).second) continue;
            const auto owners = wiring.owners_of_net.find(net);
            if (owners == wiring.owners_of_net.end()) continue;
            for (const auto& next : owners->second) {
                if (!seen_owners.insert(next).second) continue;
                if (const Json* cell = FindCell(graph, next)) reached.push_back(cell);
                frontier.push_back(next);
            }
        }
    }
    return reached;
}

// The clock net names a cell is sensitive to: its `CLK` pin(s).
std::set<std::string> ClocksOf(const Json& graph, const std::string& def_id,
                               const std::string& cell_id) {
    std::set<std::string> clocks;
    std::map<std::string, std::string> net_names;
    for (const auto& net : graph.value("nets", Json::array())) {
        if (!net.is_object()) continue;
        net_names[net.value("id", "")] = net.value("name", "");
    }
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        if (connection.value("owner", "") != cell_id) continue;
        const std::string pin = connection.value("pin", "");
        if (pin != "CLK" && pin != "C") continue;
        for (const auto& net : NetsOf(connection)) {
            const auto found = net_names.find(net);
            clocks.insert(found == net_names.end() ? net : found->second);
        }
    }
    return clocks;
}

}  // namespace

Json BehaviourFacts(const Json& graph, const std::string& definition) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("behaviour.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    Json sequential = Json::array();
    Json latches = Json::array();
    Json memories = Json::array();
    std::set<std::string> clocks;
    for (const auto& cell : graph.value("cells", Json::array())) {
        if (!cell.is_object()) continue;
        if (cell.value("parent", "") != def_id) continue;
        const std::string type = cell.value("cell_type", "");
        if (IsLatch(type)) {
            latches.push_back({{"id", cell.value("id", "")},
                               {"name", cell.value("name", "")},
                               {"type", type}});
        } else if (IsSequential(type)) {
            sequential.push_back({{"id", cell.value("id", "")},
                                  {"name", cell.value("name", "")},
                                  {"type", type}});
            for (const auto& clock :
                 ClocksOf(graph, def_id, cell.value("id", ""))) {
                clocks.insert(clock);
            }
        } else if (IsMemory(type)) {
            memories.push_back({{"id", cell.value("id", "")},
                                {"name", cell.value("name", "")},
                                {"type", type}});
        }
    }
    Json clock_list = Json::array();
    for (const auto& clock : clocks) clock_list.push_back(clock);
    return {{"schema", kBehaviourSchema},
            {"ok", true},
            {"definition", def->value("name", "")},
            {"sequential", sequential},
            {"latches", latches},
            {"memories", memories},
            {"clocks", clock_list},
            {"counts", {{"sequential", sequential.size()},
                        {"latches", latches.size()},
                        {"memories", memories.size()},
                        {"clocks", clock_list.size()}}},
            {"note", latches.empty()
                         ? "no level-sensitive latch: the sequential behaviour is "
                           "edge-triggered and modelled"
                         : "this definition holds a level-sensitive latch, whose "
                           "behaviour is not modelled here"}};
}

Json CheckEditAllowed(const Json& graph, const std::string& definition,
                      const std::string& target) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("behaviour.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    const Json* cell = FindCell(graph, target);
    if (cell == nullptr) {
        return Refusal("behaviour.unknown_target",
                       "no cell with id " + target + " in " + definition);
    }
    const std::string type = cell->value("cell_type", "");
    // A memory cell is not an editable unit here: its behaviour is a read/write
    // schedule, and lowering it is a separate capability.
    if (IsMemory(type)) {
        return Refusal("behaviour.memory_target",
                       "the target is " + type +
                           ", a memory cell: lower it first (capability "
                           "memory-lowering) instead of editing it in place");
    }
    const Json facts = BehaviourFacts(graph, definition);
    if (!facts.value("ok", false)) return facts;

    // A latch anywhere in the reachable cone makes the behaviour unmodelled.
    std::vector<const Json*> cone = Cone(graph, def_id, target);
    std::vector<std::string> latch_ids;
    std::vector<std::string> sequential_ids;
    std::set<std::string> clocks;
    for (const auto* reached : cone) {
        const std::string reached_type = reached->value("cell_type", "");
        if (IsLatch(reached_type)) latch_ids.push_back(reached->value("id", ""));
        else if (IsSequential(reached_type)) {
            sequential_ids.push_back(reached->value("id", ""));
            for (const auto& clock :
                 ClocksOf(graph, def_id, reached->value("id", ""))) {
                clocks.insert(clock);
            }
        }
    }
    Json found = {{"cone_cells", cone.size()},
                  {"sequential", static_cast<int>(sequential_ids.size())},
                  {"latches", static_cast<int>(latch_ids.size())}};
    if (!latch_ids.empty()) {
        return Refusal("behaviour.latch_in_path",
                       "the target reaches a level-sensitive latch (" +
                           latch_ids.front() +
                           "); latch behaviour is not modelled, so an edit here "
                           "could change it silently",
                       found);
    }
    // More than one clock in the cone: the edit would cross a clock domain.
    if (clocks.size() > 1) {
        Json names = Json::array();
        for (const auto& clock : clocks) names.push_back(clock);
        found["clocks"] = names;
        return Refusal("behaviour.cross_domain",
                       "the target reaches registers on " +
                           std::to_string(clocks.size()) +
                           " clocks, so editing it would cross a clock domain without "
                           "a synchroniser model",
                       found);
    }
    // Inside a sequential cone: the flattening already happened, and a plain edit
    // cannot say whether it means "before this register" or "after it".
    if (!sequential_ids.empty()) {
        return Refusal("behaviour.sequential_cone",
                       "the target drives or is driven by " +
                           std::to_string(sequential_ids.size()) +
                           " register(s); the process has already been lowered, so an "
                           "edit here cannot state whether it applies before or after "
                           "the register. Use the sequential intent family, which names "
                           "the register and its D/EN/RST pins",
                       found);
    }
    return {{"schema", kBehaviourSchema},
            {"ok", true},
            {"target", target},
            {"type", type},
            {"checked", found},
            {"reason", "the target reaches no register and no latch, so its behaviour "
                       "is combinational and an edit cannot change an assignment order, "
                       "a priority chain or a latch"}};
}

}  // namespace sigflow::graph_edit
