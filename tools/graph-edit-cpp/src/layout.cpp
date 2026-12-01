#include "graph_edit/layout.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sigflow::graph_edit {
namespace {
using Json = nlohmann::json;
constexpr double kNodeWidth = 160;
constexpr double kGateWidth = 108;
constexpr double kPortWidth = 96;
constexpr double kMinHeight = 52;
constexpr double kPinSpacing = 18;
constexpr double kColumnGap = 210;
constexpr double kRowGap = 32;
constexpr double kMargin = 40;

struct Pin { std::string name; std::string side; int width = 1; };

// ---------------------------------------------------------------------------
// Field access without copying
//
// `json::value("key", default)` returns by value, so the previous helpers copied
// a whole JSON subtree on every query: `IsPort` copied the complete `ports`
// array each time it was asked, which inside the layout loop nest happened
// O(owners * connections * bits * connections) times. The accessors below
// return references into the graph document and reproduce `value()`'s failure
// mode for a present-but-mistyped field.
// ---------------------------------------------------------------------------

const std::string& EmptyString() {
    static const std::string empty;
    return empty;
}

const Json& EmptyArray() {
    static const Json empty = Json::array();
    return empty;
}

const Json& EmptyObject() {
    static const Json empty = Json::object();
    return empty;
}

const Json& ArrayField(const Json& object, const char* key) {
    const auto found = object.find(key);
    if (found == object.end()) return EmptyArray();
    // Iterating a non-array JSON value throws in nlohmann; keep that explicit.
    if (!found->is_array()) (void)found->get<Json::array_t>();
    return *found;
}

const Json& ObjectField(const Json& object, const char* key) {
    const auto found = object.find(key);
    if (found == object.end()) return EmptyObject();
    if (!found->is_object()) (void)found->get<Json::object_t>();
    return *found;
}

const std::string& StringField(const Json& object, const char* key) {
    const auto found = object.find(key);
    if (found == object.end()) return EmptyString();
    // `value()` would throw for a present but non-string field: same here.
    if (!found->is_string()) (void)found->get<std::string>();
    return found->get_ref<const std::string&>();
}

const std::string& StringValue(const Json& value) {
    if (!value.is_string()) (void)value.get<std::string>();
    return value.get_ref<const std::string&>();
}

// `json::value("direction", "input")` reads as "input" when the key is absent.
const std::string& DirectionField(const Json& object) {
    const auto found = object.find("direction");
    if (found == object.end()) {
        static const std::string input = "input";
        return input;
    }
    if (!found->is_string()) (void)found->get<std::string>();
    return found->get_ref<const std::string&>();
}

// ---------------------------------------------------------------------------
// GraphIndex
//
// Read-only index over one graph document: the layout asks "is this id a port?",
// "which object has this id?", "what is this object's name?" and "which driver
// owns this net?" once per candidate, and the previous implementation answered
// every one of those with a linear scan over a JSON array. Building the maps
// once per ComputeLayout call turns those scans into hash lookups and lets the
// definition loops reuse one connection classification.
// ---------------------------------------------------------------------------
class GraphIndex {
public:
    explicit GraphIndex(const Json& graph)
        : defs_(ArrayField(graph, "defs")),
          ports_(ArrayField(graph, "ports")),
          instances_(ArrayField(graph, "instances")),
          cells_(ArrayField(graph, "cells")),
          nets_(ArrayField(graph, "nets")),
          connections_(ArrayField(graph, "connections")) {
        // ById() returns the first entry with a given id, so indexing keeps it.
        for (const auto& port : ports_) {
            const std::string& id = StringField(port, "id");
            if (port_ids_.insert(id).second) port_by_id_.emplace(id, &port);
        }
        for (const auto& instance : instances_)
            instance_by_id_.emplace(StringField(instance, "id"), &instance);
        for (const auto& cell : cells_) cell_by_id_.emplace(StringField(cell, "id"), &cell);
        // The edge pass built a `nets` map with `nets[id] = net`, so a duplicate
        // net id resolves to the last entry; only the name was ever read.
        for (const auto& net : nets_)
            net_name_by_id_[StringField(net, "id")] = StringField(net, "name");
        // The module lookup used the first definition matching a module name.
        for (const auto& definition : defs_)
            def_by_name_.emplace(StringField(definition, "name"), &definition);
    }

    const Json& defs() const { return defs_; }
    const Json& connections() const { return connections_; }
    const std::unordered_map<std::string, std::string>& net_names() const {
        return net_name_by_id_;
    }

    bool IsPort(const std::string& id) const { return port_ids_.find(id) != port_ids_.end(); }

    bool IsDriver(const Json& connection) const {
        const std::string& owner = StringField(connection, "owner");
        const std::string& direction = StringField(connection, "direction");
        return IsPort(owner) ? direction == "input" : direction == "output";
    }

    const Json* Port(const std::string& id) const { return Lookup(port_by_id_, id); }
    const Json* Instance(const std::string& id) const { return Lookup(instance_by_id_, id); }
    const Json* Cell(const std::string& id) const { return Lookup(cell_by_id_, id); }
    const Json* Definition(const std::string& name) const { return Lookup(def_by_name_, name); }

    // The name a node is sorted and labelled by: instance, then cell, then port.
    const std::string& OwnerName(const std::string& id) const {
        if (const Json* item = Instance(id)) return StringField(*item, "name");
        if (const Json* item = Cell(id)) return StringField(*item, "name");
        if (const Json* item = Port(id)) return StringField(*item, "name");
        return id;
    }

    std::string NodeKind(const Json& definition_ports, const std::string& id) const {
        for (const auto& port_id : definition_ports)
            if (StringValue(port_id) == id) return "port";
        if (Instance(id)) return "instance";
        return "cell";
    }

    std::vector<Pin> PinsOf(const std::string& node_id) const {
        std::vector<Pin> pins;
        if (const Json* instance = Instance(node_id)) {
            const Json* target = Definition(StringField(*instance, "module_ref"));
            if (!target) return pins;
            for (const auto& port_id : ArrayField(*target, "ports")) {
                const Json* port = Port(StringValue(port_id));
                if (!port) continue;
                pins.push_back({StringField(*port, "name"),
                                DirectionField(*port) == "input" ? "left" : "right",
                                port->value("width", 1)});
            }
        } else if (const Json* cell = Cell(node_id)) {
            for (const auto& pin : ArrayField(*cell, "pins")) {
                pins.push_back({StringField(pin, "pin"),
                                DirectionField(pin) == "input" ? "left" : "right",
                                pin.value("width", 1)});
            }
        }
        return pins;
    }

private:
    static const Json* Lookup(const std::unordered_map<std::string, const Json*>& map,
                              const std::string& key) {
        const auto found = map.find(key);
        return found == map.end() ? nullptr : found->second;
    }

    const Json& defs_;
    const Json& ports_;
    const Json& instances_;
    const Json& cells_;
    const Json& nets_;
    const Json& connections_;
    std::unordered_set<std::string> port_ids_;
    std::unordered_map<std::string, const Json*> port_by_id_;
    std::unordered_map<std::string, const Json*> instance_by_id_;
    std::unordered_map<std::string, const Json*> cell_by_id_;
    std::unordered_map<std::string, const Json*> def_by_name_;
    std::unordered_map<std::string, std::string> net_name_by_id_;
};

// The previous layout's rectangles, keyed by node id. The document is only read;
// keep pointers instead of copying every rectangle (each one carries its pins).
std::map<std::string, const Json*> PreservedRects(const Json& previous) {
    std::map<std::string, const Json*> result;
    if (!previous.is_object()) return result;
    const auto defs = previous.find("defs");
    if (defs == previous.end() || !defs->is_object()) return result;
    for (const auto& [def_id, def] : defs->items()) {
        (void)def_id;
        if (!def.is_object()) continue;
        const auto nodes = def.find("nodes");
        if (nodes == def.end() || !nodes->is_object()) continue;
        for (const auto& [node_id, rect] : nodes->items()) result[node_id] = &rect;
    }
    return result;
}

// ---------------------------------------------------------------------------
// Column ranking
//
// `edges` is the deduplicated driver-owner -> load-owner relation of one
// definition, and every owner starts at rank 0 except where a driver outside
// the definition contributes one step.
// ---------------------------------------------------------------------------

// Kahn order. The result covers every node exactly when the graph has no cycle.
std::vector<int> TopologicalOrder(const std::vector<std::pair<int, int>>& edges, size_t node_count) {
    std::vector<std::vector<int>> successors(node_count);
    std::vector<int> indegree(node_count, 0);
    for (const auto& edge : edges) {
        successors[static_cast<size_t>(edge.first)].push_back(edge.second);
        ++indegree[static_cast<size_t>(edge.second)];
    }
    std::vector<int> order;
    order.reserve(node_count);
    for (size_t node = 0; node < node_count; ++node)
        if (indegree[node] == 0) order.push_back(static_cast<int>(node));
    for (size_t head = 0; head < order.size(); ++head) {
        for (const int next : successors[static_cast<size_t>(order[head])])
            if (--indegree[static_cast<size_t>(next)] == 0) order.push_back(next);
    }
    return order;
}

// Iterative Tarjan, because a deep chain is a legal netlist.
std::vector<int> StronglyConnectedComponents(const std::vector<std::pair<int, int>>& edges,
                                             size_t node_count) {
    std::vector<std::vector<int>> successors(node_count);
    for (const auto& edge : edges) successors[static_cast<size_t>(edge.first)].push_back(edge.second);
    std::vector<int> index(node_count, -1), low(node_count, 0), component(node_count, -1);
    std::vector<char> on_stack(node_count, 0);
    std::vector<int> stack, call_stack, call_edge;
    int next_index = 0, next_component = 0;
    for (size_t root = 0; root < node_count; ++root) {
        if (index[root] != -1) continue;
        index[root] = low[root] = next_index++;
        stack.push_back(static_cast<int>(root));
        on_stack[root] = 1;
        call_stack.push_back(static_cast<int>(root));
        call_edge.push_back(0);
        while (!call_stack.empty()) {
            const int current = call_stack.back();
            int& next_edge = call_edge.back();
            if (next_edge < static_cast<int>(successors[static_cast<size_t>(current)].size())) {
                const int next = successors[static_cast<size_t>(current)][static_cast<size_t>(next_edge++)];
                if (index[static_cast<size_t>(next)] == -1) {
                    index[static_cast<size_t>(next)] = low[static_cast<size_t>(next)] = next_index++;
                    stack.push_back(next);
                    on_stack[static_cast<size_t>(next)] = 1;
                    call_stack.push_back(next);
                    call_edge.push_back(0);
                } else if (on_stack[static_cast<size_t>(next)]) {
                    low[static_cast<size_t>(current)] =
                        std::min(low[static_cast<size_t>(current)], index[static_cast<size_t>(next)]);
                }
                continue;
            }
            if (low[static_cast<size_t>(current)] == index[static_cast<size_t>(current)]) {
                while (true) {
                    const int member = stack.back();
                    stack.pop_back();
                    on_stack[static_cast<size_t>(member)] = 0;
                    component[static_cast<size_t>(member)] = next_component;
                    if (member == current) break;
                }
                ++next_component;
            }
            call_stack.pop_back();
            call_edge.pop_back();
            if (!call_stack.empty()) {
                const int parent = call_stack.back();
                low[static_cast<size_t>(parent)] =
                    std::min(low[static_cast<size_t>(parent)], low[static_cast<size_t>(current)]);
            }
        }
    }
    return component;
}

void PropagateLongestPath(const std::vector<std::pair<int, int>>& edges, const std::vector<int>& order,
                          std::vector<int>* rank) {
    std::vector<std::vector<int>> successors(rank->size());
    for (const auto& edge : edges) successors[static_cast<size_t>(edge.first)].push_back(edge.second);
    for (const int current : order) {
        const int candidate = (*rank)[static_cast<size_t>(current)] + 1;
        for (const int next : successors[static_cast<size_t>(current)]) {
            if (candidate > (*rank)[static_cast<size_t>(next)]) (*rank)[static_cast<size_t>(next)] = candidate;
        }
    }
}

void RankOwners(const std::vector<std::pair<int, int>>& edges, size_t node_count,
                std::vector<int>* rank) {
    const std::vector<int> order = TopologicalOrder(edges, node_count);
    if (order.size() == node_count) {
        PropagateLongestPath(edges, order, rank);
        return;
    }
    // A combinational cycle has no finite longest path. Every owner of one
    // strongly connected component shares a single rank, so the result stays a
    // layered drawing instead of unrolling the cycle to the iteration cap.
    const std::vector<int> component = StronglyConnectedComponents(edges, node_count);
    int component_count = 0;
    for (const int id : component) component_count = std::max(component_count, id + 1);
    std::vector<int> component_rank(static_cast<size_t>(component_count), 0);
    for (size_t node = 0; node < component.size(); ++node) {
        const size_t id = static_cast<size_t>(component[node]);
        component_rank[id] = std::max(component_rank[id], (*rank)[node]);
    }
    std::vector<std::pair<int, int>> condensed;
    condensed.reserve(edges.size());
    for (const auto& edge : edges) {
        const int from = component[static_cast<size_t>(edge.first)];
        const int to = component[static_cast<size_t>(edge.second)];
        if (from != to) condensed.emplace_back(from, to);
    }
    std::sort(condensed.begin(), condensed.end());
    condensed.erase(std::unique(condensed.begin(), condensed.end()), condensed.end());
    const std::vector<int> component_order =
        TopologicalOrder(condensed, static_cast<size_t>(component_count));
    PropagateLongestPath(condensed, component_order, &component_rank);
    for (size_t node = 0; node < component.size(); ++node)
        (*rank)[node] = component_rank[static_cast<size_t>(component[node])];
}

// One definition's edges, derived from the connection classification the depth
// pass already built. Only edges whose two endpoints are placed nodes exist.
Json EdgesFor(const GraphIndex& index, const std::vector<const Json*>& loads,
              const std::vector<const Json*>& drivers, const Json& nodes) {
    Json edges = Json::array();
    std::set<std::string> seen;
    const auto& net_names = index.net_names();
    // net id -> the drivers on it that are placed nodes, in graph order.
    std::unordered_map<std::string, std::vector<const Json*>> drivers_by_net;
    for (const Json* driver : drivers) {
        const std::string& owner = StringField(*driver, "owner");
        if (!nodes.contains(owner)) continue;
        for (const auto& net_id : ArrayField(*driver, "net_ids"))
            if (net_id.is_string()) drivers_by_net[StringValue(net_id)].push_back(driver);
    }
    for (const Json* load : loads) {
        const std::string& target_id = StringField(*load, "owner");
        const auto target_node = nodes.find(target_id);
        if (target_node == nodes.end()) continue;
        const std::string& target_pin = StringField(*load, "pin");
        for (const auto& net_id_json : ArrayField(*load, "net_ids")) {
            // A non-string net id never equalled a string net id before either.
            if (!net_id_json.is_string()) continue;
            const std::string& net_id = StringValue(net_id_json);
            const auto sources = drivers_by_net.find(net_id);
            if (sources == drivers_by_net.end()) continue;
            for (const Json* driver : sources->second) {
                const std::string& source_id = StringField(*driver, "owner");
                const std::string& source_pin_name = StringField(*driver, "pin");
                const std::string key =
                    source_id + "\n" + source_pin_name + "\n" + target_id + "\n" + target_pin;
                if (!seen.insert(key).second) continue;
                const auto source_node = nodes.find(source_id);
                if (source_node == nodes.end()) continue;
                const Json& source_pins = ObjectField(*source_node, "pins");
                const auto source_pin = source_pins.find(source_pin_name);
                if (source_pin == source_pins.end() || source_pin->empty()) continue;
                const Json& target_pins = ObjectField(*target_node, "pins");
                const auto target_pin_doc = target_pins.find(target_pin);
                if (target_pin_doc == target_pins.end() || target_pin_doc->empty()) continue;
                const auto net_name = net_names.find(net_id);
                edges.push_back(
                    {{"id", source_id + "." + source_pin_name + "->" + target_id + "." + target_pin},
                     {"from", {{"owner", source_id},
                               {"pin", source_pin_name},
                               {"x", source_pin->value("x", 0.0)},
                               {"y", source_pin->value("y", 0.0)}}},
                     {"to", {{"owner", target_id},
                             {"pin", target_pin},
                             {"x", target_pin_doc->value("x", 0.0)},
                             {"y", target_pin_doc->value("y", 0.0)}}},
                     {"net", net_name == net_names.end() ? std::string{} : net_name->second},
                     {"width", std::max<size_t>(1, ArrayField(*load, "bits").size())}});
            }
        }
    }
    return edges;
}
}  // namespace

Json ComputeLayout(const Json& graph, const Json& previous) {
    const GraphIndex index(graph);
    const auto previous_nodes = PreservedRects(previous);
    Json document = {{"schema", kLayoutSchema},
                     {"graph_version", StringField(graph, "version")},
                     {"top", StringField(graph, "top")},
                     {"defs", Json::object()},
                     {"preserved", Json::array()},
                     {"placed", Json::array()}};
    // Grouping the connections by owning definition once replaces the repeated
    // full scans of the connection array inside every definition and owner loop.
    std::unordered_map<std::string, std::vector<const Json*>> connections_by_parent;
    connections_by_parent.reserve(index.connections().size());
    for (const auto& connection : index.connections())
        connections_by_parent[StringField(connection, "parent")].push_back(&connection);

    for (const auto& definition : index.defs()) {
        const std::string& def_id = StringField(definition, "id");
        const Json& definition_ports = ArrayField(definition, "ports");
        std::map<std::string, int> depth;
        for (const auto& port_id : definition_ports) {
            const std::string& id = StringValue(port_id);
            const Json* port = index.Port(id);
            if (port && DirectionField(*port) == "input") depth[id] = 0;
        }
        std::vector<std::string> owners;
        {
            const Json& instances = ArrayField(definition, "instances");
            const Json& cells = ArrayField(definition, "cells");
            owners.reserve(instances.size() + cells.size());
            for (const auto& id : instances) owners.push_back(StringValue(id));
            for (const auto& id : cells) owners.push_back(StringValue(id));
        }
        for (const auto& id : owners) depth[id] = 0;

        // Split this definition's connections once: the depth pass and the edge
        // pass both need "loads" and "drivers", in graph order.
        std::vector<const Json*> loads;
        std::vector<const Json*> drivers;
        const auto grouped = connections_by_parent.find(def_id);
        if (grouped != connections_by_parent.end()) {
            loads.reserve(grouped->second.size());
            drivers.reserve(grouped->second.size());
            for (const Json* connection : grouped->second) {
                if (index.IsDriver(*connection)) drivers.push_back(connection);
                else loads.push_back(connection);
            }
        }
        // net id -> owners driving it (hoisted inner scan of the depth pass)
        std::unordered_map<std::string, std::vector<const std::string*>> drivers_by_net;
        for (const Json* driver : drivers) {
            const std::string& owner = StringField(*driver, "owner");
            for (const auto& net_id : ArrayField(*driver, "net_ids"))
                if (net_id.is_string()) drivers_by_net[StringValue(net_id)].push_back(&owner);
        }
        // Column rank: the longest driver -> load path that ends at an owner.
        //
        // The rank is the least fixed point of
        //     depth[o] = max over nets n loaded by o, over drivers d of n: depth[d] + 1
        // with every owner starting at 0. Only owners are ever updated: a driver
        // that the definition does not list (an input port, a foreign object) keeps
        // rank 0 and still contributes one step, exactly like the map lookup the
        // previous loop performed.
        //
        // The previous implementation scanned every connection once per owner per
        // pass, for up to `owners + 2` passes. On an acyclic definition that
        // converges to the longest path; on a definition with a combinational
        // cycle the value grew by one on every pass until the cap, which pushed
        // nodes into thousands of columns (a real CPU reached depth 7875 for 873
        // owners, a canvas millions of pixels wide). The longest path is computed
        // here in one pass over the driver/load edges, and a cycle is condensed
        // into a single rank instead of being unrolled to the pass cap.
        std::vector<int> rank(owners.size(), 0);
        if (!owners.empty()) {
            std::unordered_map<std::string, int> owner_index;
            owner_index.reserve(owners.size() * 2);
            for (size_t index_of_owner = 0; index_of_owner < owners.size(); ++index_of_owner)
                owner_index.emplace(owners[index_of_owner], static_cast<int>(index_of_owner));
            std::vector<std::pair<int, int>> edges;  // driver owner -> load owner
            edges.reserve(loads.size());
            for (const Json* load : loads) {
                const auto target = owner_index.find(StringField(*load, "owner"));
                if (target == owner_index.end()) continue;  // not an owner: never updated
                for (const auto& net_id : ArrayField(*load, "net_ids")) {
                    if (!net_id.is_string()) continue;
                    const auto sources = drivers_by_net.find(StringValue(net_id));
                    if (sources == drivers_by_net.end()) continue;
                    for (const std::string* driver : sources->second) {
                        const auto source = owner_index.find(*driver);
                        if (source == owner_index.end()) {
                            // A driver the definition does not list is rank 0, so it
                            // contributes exactly one step and propagates nothing.
                            rank[static_cast<size_t>(target->second)] = 1;
                            continue;
                        }
                        edges.emplace_back(source->second, target->second);
                    }
                }
            }
            std::sort(edges.begin(), edges.end());
            edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
            // The rank is the longest path, so it is computed wherever the edges
            // allow it; only a cycle needs the condensation.
            RankOwners(edges, owners.size(), &rank);
        }
        for (size_t index_of_owner = 0; index_of_owner < owners.size(); ++index_of_owner)
            depth[owners[index_of_owner]] = rank[index_of_owner];
        std::map<int, std::vector<std::string>> columns;
        std::vector<std::string> input_ports, output_ports;
        for (const auto& pid_json : definition_ports) {
            const std::string& pid = StringValue(pid_json);
            const Json* port = index.Port(pid);
            if (!port) continue;
            if (DirectionField(*port) == "input") input_ports.push_back(pid);
            else output_ports.push_back(pid);
        }
        columns[-1] = input_ports;
        for (const auto& id : owners) columns[depth[id]].push_back(id);
        int output_column = 0;
        for (const auto& [column, members] : columns) {
            (void)members;
            if (column >= 0) output_column = std::max(output_column, column + 1);
        }
        columns[output_column] = output_ports;
        Json nodes = Json::object();
        for (auto& [column, members] : columns) {
            std::sort(members.begin(), members.end(), [&index](const auto& a, const auto& b) {
                return index.OwnerName(a) < index.OwnerName(b);
            });
            const double x = kMargin + (column + 1) * kColumnGap;
            double cursor = kMargin;
            for (const auto& node_id : members) {
                std::vector<Pin> pins;
                const std::string kind = index.NodeKind(definition_ports, node_id);
                const bool is_port = kind == "port";
                if (is_port) {
                    const Json* port = index.Port(node_id);
                    pins.push_back({port ? StringField(*port, "name") : std::string(),
                                    column == -1 ? "right" : "left",
                                    port ? port->value("width", 1) : 1});
                } else {
                    pins = index.PinsOf(node_id);
                }
                const double width = is_port ? kPortWidth : (kind == "cell" ? kGateWidth : kNodeWidth);
                const double height =
                    std::max(kMinHeight, kPinSpacing * std::max<size_t>(1, pins.size()) + 20);
                const auto old = previous_nodes.find(node_id);
                bool can_keep = old != previous_nodes.end() && old->second->is_object() &&
                                old->second->contains("kind") && old->second->contains("w") &&
                                old->second->contains("h") && old->second->contains("pins") &&
                                (*old->second)["pins"].is_object();
                if (can_keep) {
                    std::set<std::string> old_names, new_names;
                    for (const auto& [name, pin] : (*old->second)["pins"].items()) {
                        (void)pin;
                        old_names.insert(name);
                    }
                    for (const auto& pin : pins) new_names.insert(pin.name);
                    can_keep = old_names == new_names;
                }
                Json rect;
                if (can_keep) {
                    rect = *old->second;
                    for (const auto& pin : pins) {
                        rect["pins"][pin.name]["side"] = pin.side;
                        rect["pins"][pin.name]["width"] = pin.width;
                        rect["pins"][pin.name]["x"] =
                            rect.value("x", 0.0) + (pin.side == "left" ? 0 : rect.value("w", 0.0));
                    }
                    document["preserved"].push_back(node_id);
                    cursor = std::max(cursor, rect.value("y", 0.0) + rect.value("h", 0.0) + kRowGap);
                } else {
                    rect = {{"x", x},          {"y", cursor},  {"w", width}, {"h", height},
                            {"kind", kind},    {"pins", Json::object()}};
                    for (size_t index_in_column = 0; index_in_column < pins.size();
                         ++index_in_column) {
                        const auto& pin = pins[index_in_column];
                        rect["pins"][pin.name] = {
                            {"x", x + (pin.side == "left" ? 0 : width)},
                            {"y", cursor + 14 + index_in_column * kPinSpacing},
                            {"side", pin.side},
                            {"width", pin.width}};
                    }
                    cursor += height + kRowGap;
                    document["placed"].push_back(node_id);
                }
                nodes[node_id] = std::move(rect);
            }
        }
        // sg_layout uses max(<node extents>, default=400/300): the default only
        // applies to a definition with no nodes, it is not a floor.
        double canvas_width = nodes.empty() ? 400.0 : 0.0;
        double canvas_height = nodes.empty() ? 300.0 : 0.0;
        for (const auto& [id, rect] : nodes.items()) {
            (void)id;
            canvas_width = std::max(canvas_width, rect.value("x", 0.0) + rect.value("w", 0.0));
            canvas_height = std::max(canvas_height, rect.value("y", 0.0) + rect.value("h", 0.0));
        }
        canvas_width += kMargin;
        canvas_height += kMargin;
        document["defs"][def_id] = {{"name", StringField(definition, "name")},
                                    {"width", canvas_width},
                                    {"height", canvas_height},
                                    {"nodes", nodes},
                                    {"edges", EdgesFor(index, loads, drivers, nodes)}};
    }
    return document;
}

bool MoveLayoutNode(Json* layout, const std::string& definition_id,
                    const std::string& node_id, double x, double y,
                    std::string* error) {
    if (!layout || !layout->is_object()) { if (error) *error = "layout is not an object"; return false; }
    if (!layout->contains("defs") || !(*layout)["defs"].contains(definition_id)) {
        if (error) *error = "definition has no layout"; return false;
    }
    auto& definition = (*layout)["defs"][definition_id];
    if (!definition.contains("nodes") || !definition["nodes"].contains(node_id)) {
        if (error) *error = "object has no layout"; return false;
    }
    auto& rect = definition["nodes"][node_id];
    const double dx = x - rect.value("x", 0.0), dy = y - rect.value("y", 0.0);
    rect["x"] = x; rect["y"] = y;
    for (auto& [name, pin] : rect["pins"].items()) { (void)name; pin["x"] = pin.value("x", 0.0) + dx; pin["y"] = pin.value("y", 0.0) + dy; }
    for (auto& edge : definition.value("edges", Json::array())) {
        if (edge.value("from", Json::object()).value("owner", "") == node_id) {
            edge["from"]["x"] = edge["from"].value("x", 0.0) + dx;
            edge["from"]["y"] = edge["from"].value("y", 0.0) + dy;
        }
        if (edge.value("to", Json::object()).value("owner", "") == node_id) {
            edge["to"]["x"] = edge["to"].value("x", 0.0) + dx;
            edge["to"]["y"] = edge["to"].value("y", 0.0) + dy;
        }
    }
    return true;
}

}  // namespace sigflow::graph_edit
