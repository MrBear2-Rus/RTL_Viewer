// U3.5 storage/sequential analyses for the C++ path (ported from sg_memory.py and
// sg_sequential.py).  Same graph document, same honesty rules: a value the netlist
// cannot express is reported in `unproven`, never guessed.
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_analysis.h"

namespace sigflow::graph_edit {
namespace {

using StrVec = std::vector<std::string>;

bool IsMemoryCell(const std::string& type) {
    static const std::set<std::string> kinds = {
        "$mem", "$mem_v2", "$memrd", "$memrd_v2", "$memwr", "$memwr_v2",
        "$meminit", "$meminit_v2"};
    return kinds.count(type) != 0;
}

bool IsReadCell(const std::string& type) {
    return type == "$memrd" || type == "$memrd_v2";
}

bool IsWriteCell(const std::string& type) {
    return type == "$memwr" || type == "$memwr_v2";
}

bool IsSequential(const std::string& type) {
    static const std::set<std::string> kinds = {
        "$dff", "$dffe", "$adff", "$adffe", "$dffsr", "$sdff", "$dffsre",
        "$dlatch", "$dlatchsr"};
    return kinds.count(type) != 0;
}

bool IsLatch(const std::string& type) {
    return type.rfind("$dlatch", 0) == 0;
}

// A Yosys parameter is either a bit string ("000…1000") or a plain value.
long long DecodeNumber(const Json& params, const std::string& key, bool* ok) {
    *ok = false;
    if (!params.is_object() || !params.contains(key)) return 0;
    const Json& value = params[key];
    if (value.is_number_integer()) {
        *ok = true;
        return value.get<long long>();
    }
    if (!value.is_string()) return 0;
    const std::string text = value.get<std::string>();
    if (text.empty()) return 0;
    bool bits = true;
    for (const char character : text) {
        if (character != '0' && character != '1') {
            bits = false;
            break;
        }
    }
    if (bits) {
        long long number = 0;
        for (const char character : text) number = number * 2 + (character - '0');
        *ok = true;
        return number;
    }
    try {
        size_t used = 0;
        const long long number = std::stoll(text, &used, 0);
        if (used == text.size()) *ok = true;
        return number;
    } catch (...) {
        return 0;
    }
}

std::string ParamText(const Json& params, const std::string& key) {
    if (!params.is_object() || !params.contains(key)) return std::string();
    const Json& value = params[key];
    if (value.is_string()) {
        std::string text = value.get<std::string>();
        if (!text.empty() && text.front() == '\\') text.erase(0, 1);
        return text;
    }
    return value.dump();
}

std::string NetName(const Json& nets, const std::string& net_id) {
    for (const auto& net : nets) {
        if (!net.is_object()) continue;
        if (net.value("id", "") == net_id) return net.value("name", net_id);
    }
    return net_id;
}

StrVec PinNets(const Json& connections, const Json& nets, const std::string& owner,
               const std::string& pin) {
    StrVec out;
    for (const auto& conn : connections) {
        if (!conn.is_object()) continue;
        if (conn.value("owner", "") != owner) continue;
        if (conn.value("pin", "") != pin) continue;
        for (const auto& net_id : conn.value("net_ids", Json::array())) {
            const std::string value = net_id.is_string() ? net_id.get<std::string>()
                                                         : net_id.dump();
            const std::string name = NetName(nets, value);
            if (name.empty()) continue;
            if (out.empty() || out.back() != name) out.push_back(name);
        }
    }
    return out;
}

int PinWidth(const Json& cell, const std::string& pin) {
    for (const auto& entry : cell.value("pins", Json::array())) {
        if (!entry.is_object()) continue;
        if (entry.value("pin", "") != pin) continue;
        return entry.value("width", 0);
    }
    return 0;
}

std::pair<std::string, bool> ClockOf(const Json& connections, const Json& nets,
                                     const std::string& owner) {
    const StrVec names = PinNets(connections, nets, owner, "CLK");
    StrVec real;
    for (const auto& name : names) {
        if (name.empty()) continue;
        if (name.rfind("1'bx", 0) == 0) continue;
        real.push_back(name);
    }
    if (real.size() == 1) return {real.front(), true};
    return {std::string(), false};
}

std::string RegisteredThrough(const Json& cells, const Json& connections,
                              const Json& nets, const StrVec& data_nets) {
    if (data_nets.empty()) return std::string();
    const std::set<std::string> wanted(data_nets.begin(), data_nets.end());
    for (const auto& cell : cells) {
        if (!cell.is_object()) continue;
        const std::string type = cell.value("cell_type", "");
        if (!IsSequential(type) || IsLatch(type)) continue;
        StrVec inputs = PinNets(connections, nets, cell.value("id", ""), "D");
        if (inputs.empty()) continue;
        const std::set<std::string> got(inputs.begin(), inputs.end());
        bool subset = true;
        for (const auto& name : got) {
            if (!wanted.count(name)) {
                subset = false;
                break;
            }
        }
        if (subset) return cell.value("name", "");
    }
    return std::string();
}

}  // namespace

Json MemoryRecords(const Json& graph) {
    const Json cells = graph.value("cells", Json::array());
    const Json connections = graph.value("connections", Json::array());
    const Json nets = graph.value("nets", Json::array());
    std::map<std::string, std::vector<Json>> grouped;
    StrVec order;
    for (const auto& cell : cells) {
        if (!cell.is_object()) continue;
        const std::string type = cell.value("cell_type", "");
        if (!IsMemoryCell(type)) continue;
        const Json params = cell.value("params", Json::object());
        std::string mem_id = ParamText(params, "MEMID");
        if (mem_id.empty()) mem_id = cell.value("name", "");
        if (!grouped.count(mem_id)) order.push_back(mem_id);
        grouped[mem_id].push_back(cell);
    }

    Json memories = Json::array();
    int read_ports = 0;
    int write_ports = 0;
    for (const auto& mem_id : order) {
        const auto& entries = grouped[mem_id];
        std::set<long long> widths;
        std::set<long long> address_bits;
        for (const auto& cell : entries) {
            bool ok = false;
            const long long width = DecodeNumber(cell.value("params", Json::object()),
                                                 "WIDTH", &ok);
            if (ok) widths.insert(width);
            const long long bits = DecodeNumber(cell.value("params", Json::object()),
                                                "ABITS", &ok);
            if (ok) address_bits.insert(bits);
        }
        const long long element_width = widths.size() == 1 ? *widths.begin() : 0;
        const long long abits = address_bits.size() == 1 ? *address_bits.begin() : 0;
        Json ports = Json::array();
        Json unproven = Json::array();
        int writes = 0;
        std::set<std::string> write_clocks;
        for (const auto& cell : entries) {
            const std::string type = cell.value("cell_type", "");
            const std::string owner = cell.value("id", "");
            const auto clock = ClockOf(connections, nets, owner);
            const StrVec address = PinNets(connections, nets, owner, "ADDR");
            const StrVec data = PinNets(connections, nets, owner, "DATA");
            Json record = {{"kind", IsReadCell(type) ? "read" : "write"},
                           {"cell", cell.value("name", "")},
                           {"clock", clock.second ? Json(clock.first) : Json(nullptr)},
                           {"clocked", clock.second},
                           {"address_nets", address}, {"data_nets", data}};
            if (IsReadCell(type)) {
                bool ok = false;
                const long long transparent = DecodeNumber(
                    cell.value("params", Json::object()), "TRANSPARENT", &ok);
                record["transparent"] = ok ? transparent != 0 : false;
                const std::string via = RegisteredThrough(cells, connections, nets, data);
                record["registered_through"] = via.empty() ? Json(nullptr) : Json(via);
                record["enable_nets"] = PinNets(connections, nets, owner, "EN");
                record["enable_width"] = PinWidth(cell, "EN");
                ++read_ports;
            } else {
                const StrVec enable = PinNets(connections, nets, owner, "EN");
                const int width = PinWidth(cell, "EN");
                std::string mode = "unproven";
                if (element_width > 0 && width == element_width) mode = "masked";
                else if (width == 1) mode = "whole-word";
                if (mode == "unproven") {
                    unproven.push_back({{"code", "memory.write-mode-unproven"},
                                        {"detail", cell.value("name", "") +
                                                       " has a " + std::to_string(width) +
                                                       "-bit enable for a " +
                                                       std::to_string(element_width) +
                                                       "-bit element"}});
                }
                record["mode"] = mode;
                record["enable_nets"] = enable;
                record["enable_width"] = width;
                ++writes;
                if (clock.second) write_clocks.insert(clock.first);
            }
            ports.push_back(record);
        }
        if (writes > 1 && write_clocks.size() == 1) {
            unproven.push_back({{"code", "memory.multiple-writes-same-clock"},
                                {"detail", std::to_string(writes) +
                                               " write ports share clock " +
                                               *write_clocks.begin() +
                                               ": priority between them is encoded in "
                                               "the netlist and is not reported as a "
                                               "mode"}});
        }
        if (element_width == 0) {
            unproven.push_back({{"code", "memory.width-unproven"},
                                {"detail", "the WIDTH parameter is missing or disagrees "
                                           "between the memory cells"}});
        }
        if (abits == 0) {
            unproven.push_back({{"code", "memory.depth-unproven"},
                                {"detail", "the ABITS parameter is missing or disagrees "
                                           "between the memory cells"}});
        }
        unproven.push_back({{"code", "memory.address-text-unavailable"},
                            {"detail", "only net names are available: the source "
                                       "address expression is a separate AST lookup"}});
        Json cell_names = Json::array();
        for (const auto& cell : entries) cell_names.push_back(cell.value("name", ""));
        write_ports += writes;
        memories.push_back({{"id", mem_id},
                            {"kind", writes == 0 ? "rom" : "ram"},
                            {"element_width", element_width},
                            {"address_bits", abits},
                            {"capacity", abits > 0 ? (1LL << abits) : 0},
                            {"ports", ports},
                            {"cells", cell_names},
                            {"unproven", unproven}});
    }
    return {{"schema", "sigflow.ir/memory-records/1"}, {"ok", true},
            {"memories", memories},
            {"counts", {{"memories", memories.size()},
                        {"read_ports", read_ports},
                        {"write_ports", write_ports}}},
            {"limits", {{"capacity", "capacity is 2**ABITS (the addressable range), "
                                    "not the declared array range"},
                        {"address_text", "only net names; source text is not "
                                         "claimed"}}}};
}

Json SequentialSummary(const Json& graph) {
    const Json cells = graph.value("cells", Json::array());
    const Json connections = graph.value("connections", Json::array());
    const Json nets = graph.value("nets", Json::array());
    Json registers = Json::array();
    Json latches = Json::array();
    Json storage = Json::array();
    std::map<std::string, std::vector<std::string>> domains;
    for (const auto& cell : cells) {
        if (!cell.is_object()) continue;
        const std::string type = cell.value("cell_type", "");
        const std::string owner = cell.value("id", "");
        if (IsSequential(type)) {
            const auto clock = ClockOf(connections, nets, owner);
            Json record = {{"name", cell.value("name", "")},
                           {"type", type},
                           {"clock", clock.first}};
            if (IsLatch(type)) latches.push_back(record);
            else {
                registers.push_back(record);
                if (clock.second) domains[clock.first].push_back(cell.value("name", ""));
            }
        } else if (IsMemoryCell(type)) {
            storage.push_back({{"name", cell.value("name", "")},
                               {"type", type},
                               {"reason", "memory cells are outside the declared "
                                          "slice: no memory/fsm pass and no storage "
                                          "intent exists"}});
        }
    }
    Json domain_records = Json::array();
    for (const auto& entry : domains) {
        Json names = Json::array();
        for (const auto& name : entry.second) names.push_back(name);
        domain_records.push_back({{"clock", entry.first},
                                  {"registers", entry.second.size()},
                                  {"cells", names}});
    }
    // Crossings: a net a register in one domain drives and a register in another
    // samples.  No synchroniser claim is made.
    std::map<std::string, std::set<std::string>> writers;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> readers;
    for (const auto& cell : cells) {
        if (!cell.is_object()) continue;
        const std::string type = cell.value("cell_type", "");
        if (!IsSequential(type) || IsLatch(type)) continue;
        const std::string owner = cell.value("id", "");
        const auto clock = ClockOf(connections, nets, owner);
        if (!clock.second) continue;
        for (const auto& net : PinNets(connections, nets, owner, "Q")) {
            writers[net].insert(clock.first);
        }
        for (const auto& pin : {"D", "EN", "ARST", "SRST", "SET", "CLR"}) {
            for (const auto& net : PinNets(connections, nets, owner, pin)) {
                readers[net].push_back({clock.first, cell.value("name", "")});
            }
        }
    }
    Json crossings = Json::array();
    for (const auto& entry : writers) {
        const auto found = readers.find(entry.first);
        if (found == readers.end()) continue;
        for (const auto& reader : found->second) {
            for (const auto& writer_clock : entry.second) {
                if (writer_clock == reader.first) continue;
                crossings.push_back({{"net", entry.first},
                                     {"from_clock", writer_clock},
                                     {"to_clock", reader.first},
                                     {"reader", reader.second},
                                     {"synchronised", "unknown"},
                                     {"note", "no synchroniser analysis is claimed"}});
            }
        }
    }
    Json limits = Json::array();
    if (!storage.empty()) {
        limits.push_back({{"kind", "design"}, {"cell_class", "memory"},
                          {"count", storage.size()},
                          {"reason", "the design keeps state in memory cells, which "
                                     "this slice does not model"}});
    }
    if (domain_records.size() > 1) {
        limits.push_back({{"kind", "design"}, {"cell_class", "multi-clock"},
                          {"reason", "more than one clock domain: no cross-domain "
                                     "timing claim is made"}});
    }
    return {{"schema", "sigflow.ir/sequential-summary/1"},
            {"ok", true},
            {"registers", registers},
            {"latches", latches},
            {"storage", storage},
            {"domains", domain_records},
            {"crossings", crossings},
            {"limits", limits}};
}

}  // namespace sigflow::graph_edit
