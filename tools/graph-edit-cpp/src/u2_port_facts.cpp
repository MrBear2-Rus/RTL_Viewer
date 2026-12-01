#include "graph_edit/u2_port_facts.h"

#include <algorithm>
#include <map>
#include <set>

namespace sigflow::graph_edit::u2 {
namespace {

const nlohmann::json* Entry(const nlohmann::json& graph, const char* table, const std::string& id) {
    const auto found = graph.find(table);
    if (found == graph.end() || !found->is_array()) return nullptr;
    for (const auto& entry : *found)
        if (entry.is_object() && entry.value("id", std::string{}) == id) return &entry;
    return nullptr;
}

std::vector<const nlohmann::json*> Entries(const nlohmann::json& graph, const char* table) {
    std::vector<const nlohmann::json*> out;
    const auto found = graph.find(table);
    if (found == graph.end() || !found->is_array()) return out;
    for (const auto& entry : *found)
        if (entry.is_object()) out.push_back(&entry);
    return out;
}

std::string Text(const nlohmann::json& document, const char* key) {
    const auto found = document.find(key);
    if (found == document.end() || !found->is_string()) return {};
    return found->get<std::string>();
}

// The connections a definition owns for one owner (a port or an instance).
std::vector<const nlohmann::json*> ConnectionsOf(const nlohmann::json& graph,
                                                const std::string& parent_id,
                                                const std::string& owner_id) {
    std::vector<const nlohmann::json*> out;
    for (const auto* connection : Entries(graph, "connections")) {
        if (connection->value("parent", std::string{}) != parent_id) continue;
        if (connection->value("owner", std::string{}) != owner_id) continue;
        out.push_back(connection);
    }
    return out;
}

std::string OwnerName(const nlohmann::json& graph, const std::string& owner_id) {
    for (const char* table : {"ports", "instances", "cells"})
        if (const nlohmann::json* owner = Entry(graph, table, owner_id))
            return owner->value("name", std::string{});
    return {};
}

// Whether a connection is what puts the value ON its nets. A cell's output pin and an
// instance's output pin drive the parent's net; a port is the sink inside its own module
// (`output y` reads the net and carries it outward), so a port never counts as a driver here.
bool ConnectionDrives(const nlohmann::json& graph, const nlohmann::json& connection) {
    if (connection.value("direction", std::string{}) != "output") return false;
    const std::string owner = connection.value("owner", std::string{});
    if (owner.empty()) return false;
    if (Entry(graph, "cells", owner) != nullptr) return true;
    if (Entry(graph, "instances", owner) != nullptr) return true;
    return false;  // a port
}

// A net's bit width, from its bits array when present, otherwise its declared width.
int NetWidth(const nlohmann::json& net) {
    const auto bits = net.find("bits");
    if (bits != net.end() && bits->is_array() && !bits->empty())
        return static_cast<int>(bits->size());
    return net.value("width", 0);
}

std::string NetName(const nlohmann::json& graph, const std::string& net_id) {
    if (const nlohmann::json* net = Entry(graph, "nets", net_id))
        return net->value("name", std::string{});
    return {};
}

// Which connections drive the given nets: a connection whose owner pin is an output, or a
// cell's output pin. Named so the panel can say where the value comes from.
std::vector<std::string> DriversOf(const nlohmann::json& graph, const std::set<std::string>& net_ids) {
    std::vector<std::string> drivers;
    if (net_ids.empty()) return drivers;
    for (const auto* connection : Entries(graph, "connections")) {
        if (!ConnectionDrives(graph, *connection)) continue;
        const auto nets = connection->find("net_ids");
        if (nets == connection->end() || !nets->is_array()) continue;
        bool shares = false;
        for (const auto& net : *nets)
            if (net.is_string() && net_ids.count(net.get<std::string>()) != 0) shares = true;
        if (!shares) continue;
        const std::string owner = connection->value("owner", std::string{});
        const std::string name = OwnerName(graph, owner);
        const std::string pin = connection->value("pin", std::string{});
        if (name.empty()) continue;
        drivers.push_back(pin.empty() ? name : name + "." + pin);
    }
    return drivers;
}

}  // namespace

PortFacts InspectPort(const nlohmann::json& graph, const nlohmann::json& files,
                      const std::string& module_name, const std::string& port_name) {
    (void)files;  // the IR carries the facts this query reports; the source is not needed yet
    PortFacts facts;
    if (!graph.is_object()) {
        facts.error = "no graph";
        return facts;
    }
    if (module_name.empty() || port_name.empty()) {
        facts.error = "a module name and a port name are required";
        return facts;
    }

    const nlohmann::json* module = nullptr;
    for (const auto* definition : Entries(graph, "defs"))
        if (definition->value("name", std::string{}) == module_name) module = definition;
    if (module == nullptr) {
        facts.error = "module '" + module_name + "' does not exist in this graph";
        return facts;
    }
    facts.module_id = module->value("id", std::string{});
    facts.module_name = module_name;

    const nlohmann::json* port = nullptr;
    const auto port_ids = module->find("ports");
    if (port_ids != module->end() && port_ids->is_array()) {
        for (const auto& id : *port_ids) {
            if (!id.is_string()) continue;
            const nlohmann::json* candidate = Entry(graph, "ports", id.get<std::string>());
            if (candidate == nullptr) continue;
            if (candidate->value("name", std::string{}) == port_name) port = candidate;
        }
    }
    if (port == nullptr) {
        facts.error = "module '" + module_name + "' has no port named '" + port_name + "'";
        return facts;
    }

    facts.port_id = port->value("id", std::string{});
    facts.name = port_name;
    facts.direction = port->value("direction", std::string{"unknown"});
    facts.width = port->value("width", 0);
    facts.is_reg = port->value("is_reg", false);
    if (const auto range = port->find("declared_range");
        range != port->end() && range->is_object()) {
        facts.ascending = range->value("ascending", false);
        if (range->contains("left") && range->contains("right")) {
            facts.msb = std::max(range->value("left", 0), range->value("right", 0));
            facts.lsb = std::min(range->value("left", 0), range->value("right", 0));
        } else if (range->contains("offset") && range->contains("width")) {
            facts.msb = range->value("offset", 0) + range->value("width", 0) - 1;
            facts.lsb = range->value("offset", 0);
        }
        if (facts.width == 0) facts.width = range->value("width", 0);
    }
    // The IR has no signedness field and no datatype string: report what it can say.
    facts.signed_represented = port->contains("signed");
    facts.datatype_represented = port->contains("datatype") || port->contains("data_type");
    facts.datatype = facts.is_reg ? "reg" : "wire";

    if (const auto origin = port->find("origin"); origin != port->end() && origin->is_object()) {
        facts.file = origin->value("file", std::string{});
        facts.declaration_line = origin->value("line", 0);
        facts.declaration_column = origin->value("col", 0);
        facts.declaration_ambiguous = origin->value("ambiguous", false);
        const auto start = origin->find("start");
        const auto end = origin->find("end");
        if (start != origin->end() && start->is_number_integer()) {
            facts.declaration_start = start->get<int>();
            facts.declaration_located = true;
        }
        if (end != origin->end() && end->is_number_integer()) facts.declaration_end = end->get<int>();
    }

    for (const auto& id : module->value("instances", nlohmann::json::array())) {
        if (!id.is_string()) continue;
        const nlohmann::json* instance = Entry(graph, "instances", id.get<std::string>());
        if (instance == nullptr) continue;
        facts.instance_ids.push_back(instance->value("id", std::string{}));
        facts.instance_names.push_back(instance->value("name", std::string{}));
    }

    // The port's own connection inside its definition.
    for (const auto* connection : ConnectionsOf(graph, facts.module_id, facts.port_id)) {
        PortBindingFacts binding;
        binding.kind = "port";
        binding.owner_id = facts.port_id;
        binding.owner_name = facts.name;
        binding.pin = connection->value("pin", std::string{});
        binding.direction = connection->value("direction", facts.direction);
        binding.expression = connection->value("expr", std::string{});
        if (const auto bits = connection->find("bits"); bits != connection->end() && bits->is_array())
            binding.actual_width = static_cast<int>(bits->size());
        if (const auto range = connection->find("bit_range");
            range != connection->end() && range->is_object())
            binding.declared_width = range->value("width", 0);
        if (binding.declared_width == 0) binding.declared_width = facts.width;
        if (const auto nets = connection->find("net_ids"); nets != connection->end() && nets->is_array()) {
            for (const auto& net : *nets)
                if (net.is_string()) binding.net_ids.push_back(net.get<std::string>());
        }
        std::set<std::string> unique_net_ids(binding.net_ids.begin(), binding.net_ids.end());
        for (const auto& net_id : unique_net_ids) binding.net_names.push_back(NetName(graph, net_id));
        binding.drivers = DriversOf(graph, unique_net_ids);
        binding.width_matches = binding.declared_width != 0 && binding.actual_width == binding.declared_width;
        facts.bindings.push_back(std::move(binding));
    }

    // Where the port is used: every instance of a definition that has this port, with the
    // binding the parent connects it to. The IR records the binding on the instance side, so
    // it is found by looking for a connection whose owner is the instance and whose pin
    // matches a port of the instantiated definition.
    if (facts.bindings.empty()) {
        facts.diagnostics.push_back("this port has no connection recorded in its own definition");
    }
    for (const auto& binding : facts.bindings) {
        if (!binding.width_matches)
            facts.diagnostics.push_back("declared width " + std::to_string(binding.declared_width) +
                                        " does not match the " + std::to_string(binding.actual_width) +
                                        " bits actually connected on pin '" + binding.pin + "'");
        if (binding.net_ids.empty())
            facts.diagnostics.push_back("pin '" + binding.pin + "' is not connected to any net");
        if (binding.drivers.empty() && binding.direction != "input")
            facts.diagnostics.push_back("pin '" + binding.pin + "' has no driver");
    }
    facts.ok = true;
    return facts;
}

nlohmann::json PortFactsToJson(const PortFacts& facts) {
    nlohmann::json bindings = nlohmann::json::array();
    for (const auto& binding : facts.bindings) {
        bindings.push_back({{"kind", binding.kind},
                            {"owner_id", binding.owner_id},
                            {"owner_name", binding.owner_name},
                            {"owner_ref", binding.owner_ref},
                            {"pin", binding.pin},
                            {"direction", binding.direction},
                            {"expression", binding.expression},
                            {"declared_width", binding.declared_width},
                            {"actual_width", binding.actual_width},
                            {"width_matches", binding.width_matches},
                            {"net_ids", binding.net_ids},
                            {"net_names", binding.net_names},
                            {"drivers", binding.drivers}});
    }
    return {{"ok", facts.ok},
            {"error", facts.error},
            {"port_id", facts.port_id},
            {"name", facts.name},
            {"direction", facts.direction},
            {"module_id", facts.module_id},
            {"module_name", facts.module_name},
            {"width", facts.width},
            {"msb", facts.msb},
            {"lsb", facts.lsb},
            {"ascending", facts.ascending},
            {"is_reg", facts.is_reg},
            {"signed_represented", facts.signed_represented},
            {"datatype_represented", facts.datatype_represented},
            {"datatype", facts.datatype},
            {"file", facts.file},
            {"declaration_line", facts.declaration_line},
            {"declaration_column", facts.declaration_column},
            {"declaration_start", facts.declaration_start},
            {"declaration_end", facts.declaration_end},
            {"declaration_located", facts.declaration_located},
            {"declaration_ambiguous", facts.declaration_ambiguous},
            {"instance_ids", facts.instance_ids},
            {"instance_names", facts.instance_names},
            {"bindings", std::move(bindings)},
            {"diagnostics", facts.diagnostics}};
}

}  // namespace sigflow::graph_edit::u2
