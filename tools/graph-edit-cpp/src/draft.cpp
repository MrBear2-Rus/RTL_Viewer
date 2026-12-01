#include "graph_edit/draft.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <charconv>
#include <cctype>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "graph_edit/graph.h"
#include "graph_edit/u2_cross_project.h"
#include "graph_edit/u2_paste.h"
#include "graph_edit/u2_paste_apply.h"
#include "graph_edit/identity.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {
using Json = nlohmann::json;
using Table = std::string;

std::string Text(const Json& value, std::string fallback = {}) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_null()) return fallback;
    return value.dump();
}
std::string Arg(const Json& intent, const std::string& key, const std::string& fallback = {}) {
    const Json args = intent.value("args", Json::object());
    return Text(args.value(key, Json()), fallback);
}
const Json* Find(const Json& graph, const std::string& table, const std::string& id) {
    if (!graph.contains(table) || !graph.at(table).is_array()) return nullptr;
    for (const auto& item : graph.at(table))
        if (item.value("id", "") == id) return &item;
    return nullptr;
}
Json* FindMutable(Json& graph, const std::string& table, const std::string& id) {
    if (!graph.contains(table) || !graph[table].is_array()) return nullptr;
    for (auto& item : graph[table]) if (item.value("id", "") == id) return &item;
    return nullptr;
}
Json* FindMutableByName(Json& graph, const std::string& table, const std::string& name) {
    if (!graph.contains(table) || !graph[table].is_array()) return nullptr;
    for (auto& item : graph[table]) if (item.value("name", "") == name) return &item;
    return nullptr;
}
const Json* Definition(const Json& graph, const std::string& id_or_name) {
    if (!graph.contains("defs") || !graph.at("defs").is_array()) return nullptr;
    for (const auto& item : graph.at("defs"))
        if (item.value("id", "") == id_or_name || item.value("name", "") == id_or_name) return &item;
    return nullptr;
}
Json* DefinitionMutable(Json& graph, const std::string& id_or_name);

// The module name the SOURCE spells. Elaboration names a parameterised definition
// `$paramod\leaf\W=s32'...`, while a person, a panel and a source file all say `leaf`.
std::string SourceModuleNameOf(const std::string& def_name) {
    const std::string prefix = "$paramod\\";
    if (def_name.rfind(prefix, 0) != 0) return def_name;
    const std::size_t start = prefix.size();
    const std::size_t end = def_name.find('\\', start);
    return end == std::string::npos ? def_name.substr(start) : def_name.substr(start, end - start);
}

// Looks a definition up by its own name or by the source module name, so an edit may name
// either; when several specialisations match, the first one is used and the others are refused
// by the caller (`AmbiguousDefinitions`).
Json* DefinitionMutableBySource(Json& graph, const std::string& id_or_name) {
    if (Json* direct = DefinitionMutable(graph, id_or_name)) return direct;
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (auto& item : graph["defs"])
        if (item.value("name", "") == id_or_name || SourceModuleNameOf(item.value("name", "")) == id_or_name)
            return &item;
    return nullptr;
}

Json* DefinitionMutable(Json& graph, const std::string& id_or_name) {
    if (!graph.contains("defs")) return nullptr;
    for (auto& item : graph["defs"])
        if (item.value("id", "") == id_or_name || item.value("name", "") == id_or_name) return &item;
    return nullptr;
}
std::string TableFor(const std::string& kind) {
    if (kind == "instance") return "instances";
    if (kind == "cell") return "cells";
    if (kind == "connection") return "connections";
    if (kind == "def") return "defs";
    if (kind == "port") return "ports";
    if (kind == "net") return "nets";
    if (kind == "usesite") return "usesites";
    return {};
}
std::string BitsKey(const Json& bits) {
    std::string result;
    if (!bits.is_array()) return result;
    for (const auto& bit : bits) {
        if (!result.empty()) result.push_back(',');
        result += Text(bit);
    }
    return result;
}
bool ParsePositions(const std::string& text, std::vector<int>* positions) {
    positions->clear();
    if (text.empty()) return true;
    std::stringstream input(text);
    std::string item;
    while (std::getline(input, item, ',')) {
        if (item.empty()) return false;
        int value = 0;
        const auto parsed = std::from_chars(item.data(), item.data() + item.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != item.data() + item.size()) return false;
        positions->push_back(value);
    }
    return !positions->empty();
}
std::string Join(const Json& items) {
    std::string result;
    if (!items.is_array()) return result;
    for (const auto& item : items) { if (!result.empty()) result.push_back(','); result += Text(item); }
    return result;
}
bool IsPortOwner(const Json& graph, const std::string& id) { return Find(graph, "ports", id) != nullptr; }
bool IsDriver(const Json& graph, const Json& conn) {
    const auto direction = conn.value("direction", "");
    return IsPortOwner(graph, conn.value("owner", "")) ? direction == "input" : direction == "output";
}
std::string OwnerName(const Json& graph, const std::string& id) {
    for (const auto* table : {"ports", "instances", "cells"})
        if (const auto* item = Find(graph, table, id)) return item->value("name", "");
    return id;
}
Json* Connection(Json& graph, const std::string& owner, const std::string& pin) {
    for (auto& conn : graph["connections"])
        if (conn.value("owner", "") == owner && conn.value("pin", "") == pin) return &conn;
    return nullptr;
}
const Json* Connection(const Json& graph, const std::string& owner, const std::string& pin) {
    if (!graph.contains("connections") || !graph.at("connections").is_array()) return nullptr;
    for (const auto& conn : graph.at("connections"))
        if (conn.value("owner", "") == owner && conn.value("pin", "") == pin) return &conn;
    return nullptr;
}
int PinWidth(const Json& graph, const Json& conn) {
    const std::string owner = conn.value("owner", "");
    if (const auto* port = Find(graph, "ports", owner)) return port->value("width", 0);
    const auto bits = conn.value("bits", Json::array());
    if (!bits.empty()) return static_cast<int>(bits.size());
    const auto* inst = Find(graph, "instances", owner);
    if (inst) {
        if (const auto* target = Definition(graph, inst->value("module_ref", "")))
            for (const auto& id : target->value("ports", Json::array()))
                if (const auto* port = Find(graph, "ports", id.get<std::string>()))
                    if (port->value("name", "") == conn.value("pin", "")) return port->value("width", 0);
    }
    for (const auto& cell : graph.value("cells", Json::array()))
        if (cell.value("id", "") == owner)
            for (const auto& pin : cell.value("pins", Json::array()))
                if (pin.value("pin", "") == conn.value("pin", "")) return pin.value("width", 0);
    return 0;
}
Json Issue(const std::string& code, const std::string& message, const std::string& severity,
           const std::string& object, const std::string& group = {}, const std::string& fix = {}) {
    return {{"code", code}, {"message", message}, {"severity", severity},
            {"obj", object}, {"group", group}, {"fix", fix}};
}
void ResyncUseSites(Json& graph) {
    graph["usesites"] = Json::array();
    for (const auto& conn : graph.value("connections", Json::array())) {
        const auto& bits = conn.value("bits", Json::array());
        const auto& nets = conn.value("net_ids", Json::array());
        for (size_t index = 0; index < bits.size() && index < nets.size(); ++index) {
            Json site = {{"id", StableObjectId("use", {conn.value("id", ""), std::to_string(index)})},
                {"parent", conn.value("parent", "")}, {"net", nets[index]},
                {"owner", conn.value("owner", "")}, {"pin", conn.value("pin", "")},
                {"connection", conn.value("id", "")}, {"bit_index", index},
                {"bit", bits[index]}, {"direction", conn.value("direction", "input")},
                {"range", {{"msb", bits.size() - 1}, {"lsb", 0}, {"width", bits.size()},
                            {"direction", bits.size() == 1 ? "single" : "descending"}}}};
            const auto range = conn.value("declared_range", Json::object());
            if (range.is_object() && range.value("known", false) &&
                range.value("width", std::size_t{0}) == bits.size()) {
                const auto offset = range.value("offset", std::int64_t{0});
                site["declared_index"] = offset + static_cast<std::int64_t>(
                    range.value("ascending", false) ? bits.size() - 1 - index : index);
            }
            graph["usesites"].push_back(std::move(site));
        }
    }
}
bool CheckReferences(const Json& graph, const Json& intent, std::string* error) {
    const auto version = graph.value("version", "");
    for (const auto& ref : intent.value("refs", Json::array())) {
        const auto kind = ref.value("kind", "");
        const auto id = ref.value("id", "");
        const auto ref_version = ref.value("version", "");
        const auto table = TableFor(kind);
        if (table.empty()) { if (error) *error = "unknown reference kind: " + kind; return false; }
        if (!ref_version.empty() && ref_version != version) {
            if (error) *error = "stale reference version";
            return false;
        }
        const auto* item = Find(graph, table, id);
        if (!item) { if (error) *error = "reference object is absent from the graph: " + id; return false; }
        const auto expected = ref.value("expected", Json::object());
        if (kind == "connection" && expected.contains("bits") && BitsKey(item->value("bits", Json::array())) != Text(expected.at("bits"))) {
            if (error) *error = "connection changed since the reference was minted"; return false;
        }
        if (kind == "connection" && expected.contains("direction") && item->value("direction", "") != Text(expected.at("direction"))) {
            if (error) *error = "connection direction changed"; return false;
        }
        if ((kind == "instance" || kind == "def") && expected.contains("name") && item->value("name", "") != Text(expected.at("name"))) {
            if (error) *error = "object identity changed"; return false;
        }
        if (kind == "cell" && expected.contains("cell_type") && item->value("cell_type", "") != Text(expected.at("cell_type"))) {
            if (error) *error = "cell type changed since reference was minted"; return false;
        }
        if (kind == "port") {
            if (expected.contains("width") && std::to_string(item->value("width", 1)) != Text(expected.at("width"))) {
                if (error) *error = "port width changed"; return false;
            }
            if (expected.contains("direction") && item->value("direction", "") != Text(expected.at("direction"))) {
                if (error) *error = "port direction changed"; return false;
            }
        }
    }
    return true;
}
bool CheckExpected(const Json& graph, const Json& intent, std::string* error) {
    const auto expected = intent.value("expected", Json::object());
    const auto kind = intent.value("kind", "");
    if (kind == "connect" || kind == "disconnect") {
        const auto* conn = Connection(graph, Arg(intent, "owner"), Arg(intent, "pin"));
        if (!conn) { if (error) *error = "target connection does not exist"; return false; }
        if (expected.contains("before_bits") && BitsKey(conn->value("bits", Json::array())) != Text(expected.at("before_bits"))) {
            if (error) *error = "target pin changed since edit was prepared"; return false;
        }
    } else if (kind == "delete_instance") {
        const auto* inst = Find(graph, "instances", Arg(intent, "instance"));
        if (!inst) { if (error) *error = "instance does not exist"; return false; }
        if (expected.contains("name") && inst->value("name", "") != Text(expected.at("name"))) {
            if (error) *error = "instance changed since edit was prepared"; return false;
        }
    } else if (kind == "replace_operator" || kind == "split_shared_branch" || kind == "rewire_use_site") {
        const auto* cell = Find(graph, "cells", Arg(intent, "cell"));
        if (!cell) { if (error) *error = "cell does not exist"; return false; }
        if (expected.contains("cell_type") && cell->value("cell_type", "") != Text(expected.at("cell_type"))) {
            if (error) *error = "cell changed since edit was prepared"; return false;
        }
    } else if (kind == "delete_module") {
        const auto* def = Definition(graph, Arg(intent, "module"));
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        if (expected.contains("name") && def->value("name", "") != Text(expected.at("name"))) {
            if (error) *error = "module changed since edit was prepared"; return false;
        }
    } else if (kind == "set_param") {
        const auto* inst = Find(graph, "instances", Arg(intent, "instance"));
        if (!inst) { if (error) *error = "instance does not exist"; return false; }
        const auto params = inst->value("params", Json::object());
        const auto value = Text(params.value(Arg(intent, "name"), Json()), "");
        if (expected.contains("current") && value != Text(expected.at("current"))) {
            if (error) *error = "parameter changed since edit was prepared"; return false;
        }
    } else if (kind == "set_port") {
        const auto* def = Definition(graph, Arg(intent, "module"));
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        for (const auto& id : def->value("ports", Json::array())) {
            const auto* port = Find(graph, "ports", id.get<std::string>());
            if (!port || port->value("name", "") != Arg(intent, "name")) continue;
            if (expected.contains("width") && std::to_string(port->value("width", 1)) != Text(expected.at("width"))) {
                if (error) *error = "port width changed since edit was prepared"; return false;
            }
            if (expected.contains("direction") && port->value("direction", "") != Text(expected.at("direction"))) {
                if (error) *error = "port direction changed since edit was prepared"; return false;
            }
        }
    }
    return true;
}
std::string DefinitionName(const Json& graph, const std::string& id) {
    const auto* def = Definition(graph, id);
    return def ? def->value("name", "") : "";
}
std::string FindNetByName(const Json& graph, const std::string& parent, const std::string& name) {
    std::string found;
    for (const auto& net : graph.value("nets", Json::array()))
        if (net.value("parent", "") == parent && net.value("id", "") == name)
            return name;
    for (const auto& net : graph.value("nets", Json::array())) {
        if (net.value("parent", "") != parent || net.value("name", "") != name) continue;
        const std::string id = net.value("id", "");
        if (id.empty()) continue;
        if (!found.empty() && found != id) return {};
        found = id;
    }
    return found;
}
Json MakeEmptyOrigin() { return {{"file", ""}, {"start", 0}, {"end", 0}, {"line", 0}, {"col", 0}, {"kind", "unknown"}, {"note", "created in graph draft"}}; }

// A Verilog identifier good enough to check a rename target before it reaches the source.
bool IsIdentifierName(const std::string& name) {
    if (name.empty()) return false;
    if (!(std::isalpha(static_cast<unsigned char>(name[0])) != 0 || name[0] == '_')) return false;
    for (const char c : name)
        if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '$') return false;
    return true;
}

bool ApplyOperation(Json& graph, const Json& intent, Json* effect, Json* issues,
                    std::string* error) {
    const std::string requested_kind = intent.value("kind", "");
    // sg_draft declares split_shared_branch editable but has no handler, so the
    // Python oracle refuses it (`operation ... is not implemented`). Folding it
    // into replace_operator would apply an edit the oracle never allows, so it is
    // refused here too and stays a declared gap until both sides implement it.
    if (requested_kind == "split_shared_branch") {
        if (error) *error = "operation split_shared_branch is not implemented";
        return false;
    }
    const std::string kind = requested_kind;
    const std::string group = intent.value("group", "");
    *effect = Json::object(); *issues = Json::array();
    if (kind == "connect") {
        const auto owner = Arg(intent, "owner"), pin = Arg(intent, "pin");
        // U5.6: a plain connect cannot express a sequential edit.  If the destination
        // belongs to a sequential cell, say which intent to use instead of letting a
        // rewire silently change a D/EN/RST connection.
        if (const Json* owner_cell = Find(graph, "cells", owner)) {
            const std::string owner_type = owner_cell->value("cell_type", "");
            const bool sequential = owner_type.rfind("$d", 0) == 0 ||
                                    owner_type.rfind("$sr", 0) == 0 ||
                                    owner_type.rfind("$dlatch", 0) == 0;
            if (sequential) {
                if (error) *error = "behaviour.sequential_cone: " + owner_type +
                                    " is a sequential cell; edit its pin with "
                                    "set_sequential_pin so the clock domain is reported";
                return false;
            }
        }
        const auto src_owner = Arg(intent, "src_owner"), src_pin = Arg(intent, "src_pin");
        Json* target = Connection(graph, owner, pin);
        Json* source = Connection(graph, src_owner, src_pin);
        if (!target || !source) { if (error) *error = "source or destination pin is missing"; return false; }
        if (target->value("direction", "") == "inout" ||
            source->value("direction", "") == "inout") {
            // U5.3: an inout pin is refused by name instead of being sorted into
            // "driving" or "loading" by a rule that cannot know the direction.
            if (error) *error = "connect.inout_unsupported: an inout pin has no direction "
                                "at this level, so a connection through it would be a guess";
            return false;
        }
        if (IsDriver(graph, *target)) { if (error) *error = "cannot connect into a driving pin"; return false; }
        if (!IsDriver(graph, *source)) { if (error) *error = OwnerName(graph, src_owner) + "." + src_pin + " is not a driving pin"; return false; }
        if (target->value("parent", "") != source->value("parent", "")) { if (error) *error = "cross-definition connection needs a module port"; return false; }
        const int target_width = PinWidth(graph, *target), source_width = PinWidth(graph, *source);
        if (target_width <= 0 || source_width <= 0) {
            if (error) *error = "source or destination pin width is unknown";
            return false;
        }
        const Json before_bits = target->value("bits", Json::array()), before_nets = target->value("net_ids", Json::array());
        std::vector<int> dst_bits, src_bits;
        if (!ParsePositions(Arg(intent, "dst_bits"), &dst_bits) ||
            !ParsePositions(Arg(intent, "src_bits"), &src_bits)) {
            if (error) *error = "bit positions must be comma-separated integers";
            return false;
        }
        const std::string dst_declared = Arg(intent, "dst_declared_bits");
        const std::string src_declared = Arg(intent, "src_declared_bits");
        if (!dst_declared.empty() || !src_declared.empty()) {
            if (!dst_bits.empty() || !src_bits.empty() || dst_declared.empty() || src_declared.empty()) {
                if (error) *error = "select both declared ranges without mixing position selectors";
                return false;
            }
            std::vector<int> declared_dst, declared_src;
            if (!ParsePositions(dst_declared, &declared_dst) || !ParsePositions(src_declared, &declared_src)) {
                if (error) *error = "declared bit indices must be comma-separated integers";
                return false;
            }
            const auto convert = [](const Json& conn, int width, const std::vector<int>& declared,
                                    std::vector<int>* positions) {
                const auto range = conn.value("declared_range", Json::object());
                if (!range.is_object() || !range.value("known", false) ||
                    range.value("width", 0) != width) return false;
                const auto offset = range.value("offset", std::int64_t{0});
                const bool ascending = range.value("ascending", false);
                for (const int bit : declared) {
                    const auto relative = static_cast<std::int64_t>(bit) - offset;
                    if (relative < 0 || relative >= width) return false;
                    // The legacy position convention is the reverse of the
                    // Yosys bit-vector offset. Keep both conventions explicit.
                    positions->push_back(static_cast<int>(ascending ? relative : width - 1 - relative));
                }
                return true;
            };
            if (!convert(*target, target_width, declared_dst, &dst_bits) ||
                !convert(*source, source_width, declared_src, &src_bits)) {
                if (error) *error = "declared range is unknown or a selected index is outside it";
                return false;
            }
        }
        *effect = {{"owner", owner}, {"owner_name", OwnerName(graph, owner)}, {"pin", pin},
                   {"parent", target->value("parent", "")}, {"def_name", DefinitionName(graph, target->value("parent", ""))},
                   {"src_owner", src_owner}, {"src_pin", src_pin}, {"src_name", OwnerName(graph, src_owner)},
                   {"before_bits", BitsKey(before_bits)}, {"before_nets", Join(before_nets)},
                   {"width", std::to_string(target_width)}, {"src_width", std::to_string(source_width)},
                   {"dst_bits", Arg(intent, "dst_bits")}, {"src_bits", Arg(intent, "src_bits")},
                   {"dst_declared_bits", dst_declared}, {"src_declared_bits", src_declared}};
        if (!dst_bits.empty() || !src_bits.empty()) {
            if (dst_bits.empty() || dst_bits.size() != src_bits.size()) {
                if (error) *error = "a bit-slice connection needs the same non-zero number of source and destination bits";
                return false;
            }
            if (std::set<int>(dst_bits.begin(), dst_bits.end()).size() != dst_bits.size()) {
                if (error) *error = "a bit-slice connection cannot select the same destination bit twice";
                return false;
            }
            if (target->value("bits", Json::array()).size() != static_cast<size_t>(target_width) ||
                target->value("net_ids", Json::array()).size() != static_cast<size_t>(target_width) ||
                source->value("bits", Json::array()).size() != static_cast<size_t>(source_width) ||
                source->value("net_ids", Json::array()).size() != static_cast<size_t>(source_width)) {
                if (error) *error = "bit-slice editing requires fully connected source and destination pins";
                return false;
            }
            for (const int position : dst_bits) if (position < 0 || position >= target_width) {
                if (error) *error = "destination bit is outside the pin range"; return false;
            }
            for (const int position : src_bits) if (position < 0 || position >= source_width) {
                if (error) *error = "source bit is outside the pin range"; return false;
            }
            auto updated_bits = target->value("bits", Json::array());
            auto updated_nets = target->value("net_ids", Json::array());
            for (size_t i = 0; i < dst_bits.size(); ++i) {
                const auto dst_index = static_cast<size_t>(target_width - 1 - dst_bits[i]);
                const auto src_index = static_cast<size_t>(source_width - 1 - src_bits[i]);
                updated_bits[dst_index] = source->at("bits").at(src_index);
                updated_nets[dst_index] = source->at("net_ids").at(src_index);
            }
            target->at("bits") = updated_bits;
            target->at("net_ids") = updated_nets;
            (*effect)["after_bits"] = BitsKey(updated_bits);
            (*effect)["after_nets"] = Join(updated_nets);
            (*effect)["slice"] = "1";
            if (!dst_declared.empty()) {
                issues->push_back(Issue("DECLARED_SLICE_WRITEBACK_PENDING",
                    "declared-index slice editing requires source mapping and writeback support before submission",
                    "blocking", target->value("id", ""), group));
            }
            issues->push_back(Issue("PARTIAL_CONNECTION", OwnerName(graph, owner) + "." + pin +
                " only selected bits change; other destination bits keep their existing connections",
                "info", target->value("id", ""), group));
            std::set<int> selected(dst_bits.begin(), dst_bits.end());
            for (int position = 0; position < target_width; ++position) {
                if (selected.count(position)) continue;
                const auto index = static_cast<size_t>(target_width - 1 - position);
                const auto bit = updated_bits.at(index);
                bool named = false, driven = false;
                for (const auto& net : graph.value("nets", Json::array())) {
                    if (net.value("parent", "") != target->value("parent", "")) continue;
                    const auto net_bits = net.value("bits", Json::array());
                    if (std::find(net_bits.begin(), net_bits.end(), bit) == net_bits.end()) continue;
                    if (net.value("hide_name", false) || net.value("name", "").empty()) continue;
                    named = true;
                    for (const auto& conn : graph.value("connections", Json::array())) {
                        if (conn.value("parent", "") != target->value("parent", "")) continue;
                        const auto connection_nets = conn.value("net_ids", Json::array());
                        if (IsDriver(graph, conn) && std::find(connection_nets.begin(),
                            connection_nets.end(), net.value("id", "")) != connection_nets.end()) driven = true;
                    }
                }
                if (!named) issues->push_back(Issue("SLICE_BIT_UNNAMEABLE", "an unchanged destination bit has no visible signal name", "blocking", target->value("id", ""), group));
                else if (!driven) issues->push_back(Issue("SLICE_BIT_UNDRIVEN", "an unchanged destination bit is not driven", "blocking", target->value("id", ""), group));
            }
            ResyncUseSites(graph);
            return true;
        }
        if (target_width != source_width) {
            (*effect)["after_bits"] = ""; (*effect)["after_nets"] = "";
            target->at("bits") = Json::array(); target->at("net_ids") = Json::array();
            issues->push_back(Issue("WIDTH_PENDING", OwnerName(graph, owner) + "." + pin +
                " is " + std::to_string(target_width) + " bits but " + OwnerName(graph, src_owner) + "." +
                src_pin + " is " + std::to_string(source_width) + "; choose a bit range",
                "blocking", target->value("id", ""), group));
        } else {
            if (source->value("net_ids", Json::array()).empty()) {
                // An unconnected driver (such as a newly placed or pasted instance's output)
                // has no net yet; synthesize one so both endpoints share a real net and edges
                // appear in the layout.
                const std::string parent = target->value("parent", "");
                const std::string def_name = DefinitionName(graph, parent);
                std::string base = "w_" + OwnerName(graph, src_owner) + "_" + src_pin;
                for (char& c : base) {
                    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) c = '_';
                }
                if (base.empty() || !(std::isalpha(static_cast<unsigned char>(base[0])) || base[0] == '_')) {
                    base = "w_" + base;
                }
                std::set<std::string> used_names;
                for (const char* table : {"nets", "instances", "cells"}) {
                    for (const auto& item : graph.value(table, Json::array())) {
                        if (item.value("parent", "") == parent) used_names.insert(item.value("name", ""));
                    }
                }
                if (const Json* parent_def = Definition(graph, parent)) {
                    for (const auto& pid : parent_def->value("ports", Json::array())) {
                        if (pid.is_string()) {
                            if (const Json* port = Find(graph, "ports", pid.get<std::string>()))
                                used_names.insert(port->value("name", ""));
                        }
                    }
                }
                std::string net_name = base;
                for (int suffix = 1; used_names.count(net_name); ++suffix) {
                    net_name = base + "_" + std::to_string(suffix);
                }
                int max_bit = 1;
                for (const auto& net : graph.value("nets", Json::array())) {
                    for (const auto& b : net.value("bits", Json::array())) {
                        if (b.is_number_integer()) max_bit = std::max(max_bit, b.get<int>());
                    }
                }
                for (const auto& conn : graph.value("connections", Json::array())) {
                    for (const auto& b : conn.value("bits", Json::array())) {
                        if (b.is_number_integer()) max_bit = std::max(max_bit, b.get<int>());
                    }
                }
                const std::string net_id = StableObjectId("net", {def_name, net_name});
                Json new_bits = Json::array();
                Json new_nets = Json::array();
                for (int i = 0; i < source_width; ++i) {
                    new_bits.push_back(max_bit + 1 + i);
                    new_nets.push_back(net_id);
                }
                graph["nets"].push_back({{"id", net_id}, {"parent", parent}, {"name", net_name},
                                         {"width", source_width}, {"bits", new_bits},
                                         {"hide_name", false}, {"origin", MakeEmptyOrigin()}});
                (*source)["bits"] = new_bits;
                (*source)["net_ids"] = new_nets;
                (*effect)["created_net"] = net_id;
                (*effect)["net_name"] = net_name;
            }
            (*effect)["after_bits"] = BitsKey(source->value("bits", Json::array()));
            (*effect)["after_nets"] = Join(source->value("net_ids", Json::array()));
            (*target)["bits"] = source->value("bits", Json::array());
            (*target)["net_ids"] = source->value("net_ids", Json::array());
            if (OwnerName(graph, owner) == OwnerName(graph, src_owner))
                issues->push_back(Issue("SELF_CONNECT", "a pin cannot be driven by its own object",
                    "blocking", target->value("id", ""), group));
        }
        ResyncUseSites(graph); return true;
    }
    if (kind == "disconnect") {
        const auto owner = Arg(intent, "owner"), pin = Arg(intent, "pin");
        Json* conn = Connection(graph, owner, pin);
        if (!conn) { if (error) *error = "connection does not exist"; return false; }
        if (IsDriver(graph, *conn)) { if (error) *error = "disconnecting an output pin would leave its net undriven; delete the instance instead"; return false; }
        *effect = {{"owner", owner}, {"pin", pin}, {"parent", conn->value("parent", "")},
                   {"def_name", DefinitionName(graph, conn->value("parent", ""))},
                   {"owner_name", OwnerName(graph, owner)}, {"before_bits", BitsKey(conn->value("bits", Json::array()))},
                   {"before_nets", Join(conn->value("net_ids", Json::array()))}, {"after_bits", ""}, {"after_nets", ""}};
        conn->at("bits") = Json::array(); conn->at("net_ids") = Json::array();
        issues->push_back(Issue("PIN_DANGLING", OwnerName(graph, owner) + "." + pin + " is left dangling",
                                "warning", conn->value("id", ""), group));
        ResyncUseSites(graph); return true;
    }
    if (kind == "delete_instance") {
        const auto instance_id = Arg(intent, "instance");
        Json* inst = FindMutable(graph, "instances", instance_id);
        if (!inst) { if (error) *error = "instance does not exist"; return false; }
        const Json saved = *inst;
        const auto parent = saved.value("parent", ""), name = saved.value("name", "");
        *effect = {{"instance", instance_id}, {"name", name}, {"module_ref", saved.value("module_ref", "")},
                   {"parent", parent}, {"def_name", DefinitionName(graph, parent)}};
        Json affected_nets = Json::array();
        auto& conns = graph["connections"];
        for (auto it = conns.begin(); it != conns.end();) {
            if (it->value("owner", "") == instance_id) {
                if (IsDriver(graph, *it)) for (const auto& net : it->value("net_ids", Json::array())) affected_nets.push_back(net);
                it = conns.erase(it);
            } else ++it;
        }
        auto* def = DefinitionMutable(graph, parent);
        if (def) { Json updated = Json::array(); for (const auto& id : def->value("instances", Json::array())) if (id != instance_id) updated.push_back(id); def->at("instances") = std::move(updated); }
        auto& instances = graph["instances"];
        instances.erase(std::remove_if(instances.begin(), instances.end(), [&](const Json& item) { return item.value("id", "") == instance_id; }), instances.end());
        (*effect)["dangling_nets"] = Join(affected_nets);
        issues->push_back(Issue("INST_DELETED_DANGLING", "instance " + name + " removed; its driven nets are not bypassed",
                                "warning", instance_id, group));
        // A top-level output that loses its last driver is a blocking draft problem,
        // not a warning: sg_draft._op_delete_instance reports OUTPUT_UNDRIVEN so the
        // draft can never be submitted in that state.
        if (def && parent == graph.value("top", "")) {
            std::string lost;
            for (const auto& port_id_json : def->value("ports", Json::array())) {
                const std::string port_id = port_id_json.is_string() ? port_id_json.get<std::string>() : "";
                const Json* port = Find(graph, "ports", port_id);
                if (!port || port->value("direction", "") != "output") continue;
                const Json* port_conn = Connection(graph, port_id, port->value("name", ""));
                if (!port_conn) continue;
                bool driven = false;
                const Json port_bits = port_conn->value("bits", Json::array());
                for (const auto& other : graph.value("connections", Json::array())) {
                    if (!IsDriver(graph, other) || other.value("parent", "") != parent) continue;
                    for (const auto& bit : other.value("bits", Json::array())) {
                        for (const auto& wanted : port_bits)
                            if (bit == wanted) driven = true;
                    }
                }
                if (driven) continue;
                if (!lost.empty()) lost += ", ";
                lost += port->value("name", "");
            }
            if (!lost.empty())
                issues->push_back(Issue("OUTPUT_UNDRIVEN",
                    "top-level output(s) " + lost + " would lose their last driver with " + name +
                        "; wire a new driver before submitting",
                    "blocking", instance_id, group));
        }
        ResyncUseSites(graph); return true;
    }
    if (kind == "add_instance") {
        const auto module = Arg(intent, "module"), name = Arg(intent, "name");
        const auto requested_parent = Arg(intent, "parent", graph.value("top", ""));
        const auto* target = Definition(graph, module);
        Json* parent_def = DefinitionMutable(graph, requested_parent);
        if (!target || !parent_def) { if (error) *error = "module or parent definition does not exist"; return false; }
        const std::string parent = parent_def->value("id", "");
        if (name.empty() || !(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_') ||
            !std::all_of(name.begin() + 1, name.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '_' || c == '$';
            })) { if (error) *error = "instance name must be a simple Verilog identifier"; return false; }
        std::vector<std::string> pending{target->value("id", "")};
        std::set<std::string> visited;
        while (!pending.empty()) {
            const std::string current = pending.back();
            pending.pop_back();
            if (current == parent) { if (error) *error = "adding this instance would create recursive hierarchy"; return false; }
            if (!visited.insert(current).second) continue;
            for (const auto& existing : graph.value("instances", Json::array())) {
                if (existing.value("parent", "") != current) continue;
                const auto* child = Definition(graph, existing.value("module_ref", ""));
                if (child) pending.push_back(child->value("id", ""));
            }
        }
        for (const auto& inst : graph.value("instances", Json::array()))
            if (inst.value("parent", "") == parent && inst.value("name", "") == name) {
                if (error) *error = "instance name already exists in parent definition"; return false;
            }
        for (const auto* table : {"cells", "nets"})
            for (const auto& object : graph.value(table, Json::array()))
                if (object.value("parent", "") == parent && object.value("name", "") == name) {
                    if (error) *error = "instance name conflicts with an existing object"; return false;
                }
        for (const auto& port_id : parent_def->value("ports", Json::array())) {
            if (!port_id.is_string()) continue;
            const auto* port = Find(graph, "ports", port_id.get<std::string>());
            if (port && port->value("name", "") == name) {
                if (error) *error = "instance name conflicts with an existing port"; return false;
            }
        }
        const std::string parent_name = parent_def->value("name", "");
        const std::string instance_id = StableObjectId("inst", {parent_name, name});
        graph["instances"].push_back({{"id", instance_id}, {"name", name}, {"parent", parent},
            {"module_ref", target->value("name", module)}, {"params", Json::object()},
            {"origin", MakeEmptyOrigin()}, {"kind", "instance"}, {"specialization", ""}});
        parent_def = DefinitionMutable(graph, parent);
        parent_def->at("instances").push_back(instance_id);
        for (const auto& port_id : target->value("ports", Json::array())) {
            const auto* port = Find(graph, "ports", port_id.get<std::string>()); if (!port) continue;
            const std::string conn_id = StableObjectId("def", {parent_name, "conn", name + "." + port->value("name", "")});
            graph["connections"].push_back({{"id", conn_id}, {"parent", parent}, {"owner", instance_id},
                {"pin", port->value("name", "")}, {"direction", port->value("direction", "input")},
                {"net_ids", Json::array()}, {"bits", Json::array()}, {"origin", MakeEmptyOrigin()}, {"expr", ""},
                {"declared_range", port->value("declared_range", Json{{"known", false}})},
                {"bit_range", {{"msb", 0}, {"lsb", 0}, {"width", 0}, {"direction", "single"}}}});
        }
        *effect = {{"instance", instance_id}, {"name", name}, {"module_ref", module}, {"parent", parent}, {"def_name", parent_name}};
        issues->push_back(Issue("PIN_UNCONNECTED", name + " was placed with every port unconnected", "warning", instance_id, group));
        return true;
    }
    if (kind == "add_module") {
        const auto name = Arg(intent, "name"), file = Arg(intent, "file");
        for (const auto& def : graph.value("defs", Json::array())) if (def.value("name", "") == name) {
            if (error) *error = "module already exists"; return false;
        }
        if (name.empty()) { if (error) *error = "module name must not be empty"; return false; }
        const auto id = StableObjectId("def", {name});
        graph["defs"].push_back({{"id", id}, {"name", name}, {"file", file}, {"origin", MakeEmptyOrigin()},
            {"ports", Json::array()}, {"instances", Json::array()}, {"cells", Json::array()},
            {"attrs", Json::object()}, {"kind", "def"}, {"base_name", ""}});
        *effect = {{"def", id}, {"name", name}, {"file", file}}; return true;
    }
    if (kind == "delete_module") {
        const auto name = Arg(intent, "module");
        Json* def = DefinitionMutable(graph, name);
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        if (def->value("id", "") == graph.value("top", "")) { if (error) *error = "the selected definition is the project top and cannot be deleted"; return false; }
        for (const auto& inst : graph.value("instances", Json::array())) if (inst.value("module_ref", "") == name) {
            if (error) *error = "module is still instantiated; delete those instances first"; return false;
        }
        const Json saved = *def;
        const auto id = saved.value("id", ""), file = saved.value("file", "");
        *effect = {{"def", id}, {"name", name}, {"file", file}};
        std::set<std::string> ports;
        std::set<std::string> child_instances, child_cells;
        for (const auto& pid : saved.value("ports", Json::array())) ports.insert(pid.get<std::string>());
        for (const auto& child : saved.value("instances", Json::array())) child_instances.insert(child.get<std::string>());
        for (const auto& child : saved.value("cells", Json::array())) child_cells.insert(child.get<std::string>());
        auto& port_list = graph["ports"];
        port_list.erase(std::remove_if(port_list.begin(), port_list.end(), [&](const Json& p) { return ports.count(p.value("id", "")); }), port_list.end());
        auto& instance_list = graph["instances"];
        instance_list.erase(std::remove_if(instance_list.begin(), instance_list.end(), [&](const Json& item) { return child_instances.count(item.value("id", "")); }), instance_list.end());
        auto& cell_list = graph["cells"];
        cell_list.erase(std::remove_if(cell_list.begin(), cell_list.end(), [&](const Json& item) { return child_cells.count(item.value("id", "")); }), cell_list.end());
        auto& conn_list = graph["connections"];
        conn_list.erase(std::remove_if(conn_list.begin(), conn_list.end(), [&](const Json& c) {
            return c.value("parent", "") == id || ports.count(c.value("owner", "")) ||
                   child_instances.count(c.value("owner", "")) || child_cells.count(c.value("owner", ""));
        }), conn_list.end());
        auto& net_list = graph["nets"];
        net_list.erase(std::remove_if(net_list.begin(), net_list.end(), [&](const Json& net) { return net.value("parent", "") == id; }), net_list.end());
        auto& def_list = graph["defs"];
        def_list.erase(std::remove_if(def_list.begin(), def_list.end(), [&](const Json& d) { return d.value("id", "") == id; }), def_list.end());
        ResyncUseSites(graph); return true;
    }
    if (kind == "add_port") {
        const auto module = Arg(intent, "module"), name = Arg(intent, "name");
        const auto direction = Arg(intent, "direction", "input");
        const int width = std::stoi(Arg(intent, "width", "1"));
        Json* def = DefinitionMutable(graph, module);
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        if (direction != "input" && direction != "output" && direction != "inout") { if (error) *error = "unsupported port direction"; return false; }
        if (width < 1) { if (error) *error = "port width must be positive"; return false; }
        for (const auto& id : def->value("ports", Json::array())) if (const auto* port = Find(graph, "ports", id.get<std::string>()); port && port->value("name", "") == name) {
            if (error) *error = "port name already exists"; return false;
        }
        const auto def_id = def->value("id", "");
        const auto port_id = StableObjectId("def", {module, "port", name});
        graph["ports"].push_back({{"id", port_id}, {"name", name}, {"direction", direction}, {"width", width},
                                  {"is_reg", false}, {"origin", MakeEmptyOrigin()}});
        def = DefinitionMutable(graph, def_id); def->at("ports").push_back(port_id);
        Json affected = Json::array();
        for (const auto& inst : graph.value("instances", Json::array())) if (inst.value("module_ref", "") == module) {
            affected.push_back(inst.value("name", ""));
            const auto parent_name = DefinitionName(graph, inst.value("parent", ""));
            const auto conn_id = StableObjectId("def", {parent_name, "conn", inst.value("name", "") + "." + name});
            graph["connections"].push_back({{"id", conn_id}, {"parent", inst.value("parent", "")},
                {"owner", inst.value("id", "")}, {"pin", name}, {"direction", direction},
                {"net_ids", Json::array()}, {"bits", Json::array()}, {"origin", MakeEmptyOrigin()}, {"expr", ""},
                {"bit_range", {{"msb", 0}, {"lsb", 0}, {"width", 0}, {"direction", "single"}}}});
        }
        *effect = {{"def", def_id}, {"module", module}, {"port", port_id}, {"name", name},
                   {"direction", direction}, {"width", std::to_string(width)}, {"affected", Join(affected)}};
        if (!affected.empty()) issues->push_back(Issue("INST_PORT_MISSING", "instances need a binding for new port " + name,
            "warning", def_id, group));
        return true;
    }
    if (kind == "delete_port") {
        const auto module = Arg(intent, "module"), name = Arg(intent, "name");
        Json* def = DefinitionMutable(graph, module);
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        std::string port_id; Json saved;
        for (const auto& id : def->value("ports", Json::array())) if (const auto* port = Find(graph, "ports", id.get<std::string>()); port && port->value("name", "") == name) { port_id = id.get<std::string>(); saved = *port; break; }
        if (port_id.empty()) { if (error) *error = "module has no such port"; return false; }
        Json affected = Json::array();
        for (const auto& inst : graph.value("instances", Json::array())) if (inst.value("module_ref", "") == module && Connection(graph, inst.value("id", ""), name)) affected.push_back(inst.value("name", ""));
        if (!affected.empty() && Arg(intent, "cascade", "1") != "1") { if (error) *error = "port is bound by instances; enable cascade"; return false; }
        def->at("ports").erase(std::remove(def->at("ports").begin(), def->at("ports").end(), port_id), def->at("ports").end());
        auto& ports = graph["ports"]; ports.erase(std::remove_if(ports.begin(), ports.end(), [&](const Json& p) { return p.value("id", "") == port_id; }), ports.end());
        auto& connections = graph["connections"]; connections.erase(std::remove_if(connections.begin(), connections.end(), [&](const Json& c) {
            if (c.value("owner", "") == port_id) return true;
            const auto* inst = Find(graph, "instances", c.value("owner", ""));
            return inst && inst->value("module_ref", "") == module && c.value("pin", "") == name;
        }), connections.end());
        *effect = {{"def", def->value("id", "")}, {"module", module}, {"name", name},
                   {"direction", saved.value("direction", "input")}, {"width", std::to_string(saved.value("width", 1))},
                   {"affected", Join(affected)}};
        if (!affected.empty()) issues->push_back(Issue("INST_PORT_REMOVED", "bindings removed from instances for port " + name,
            "warning", def->value("id", ""), group));
        ResyncUseSites(graph); return true;
    }
    if (kind == "rename_port") {
        // A rename is one identifier per place: the declaration and every binding that names it.
        // Everything else keeps its bytes, which is what makes the write-back a span patch.
        const auto module = Arg(intent, "module"), name = Arg(intent, "name");
        const auto from = Arg(intent, "from", name), to = Arg(intent, "to");
        if (to.empty()) { if (error) *error = "a rename needs the new name"; return false; }
        if (!IsIdentifierName(to)) { if (error) *error = "'" + to + "' is not a legal identifier"; return false; }
        Json* def = DefinitionMutableBySource(graph, module);
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        Json* port = nullptr;
        for (const auto& id : def->value("ports", Json::array()))
            if (auto* candidate = FindMutable(graph, "ports", id.get<std::string>());
                candidate && candidate->value("name", "") == from) { port = candidate; break; }
        if (!port) { if (error) *error = "module has no port named '" + from + "'"; return false; }
        // The new name must not already exist as a port of this definition, nor as a net, or the
        // rename would silently shadow something.
        for (const auto& id : def->value("ports", Json::array())) {
            const auto* other = Find(graph, "ports", id.get<std::string>());
            if (other != nullptr && other->value("name", "") == to) {
                if (error) *error = "module already has a port named '" + to + "'";
                return false;
            }
        }
        for (const auto& net : graph.value("nets", Json::array()))
            if (net.value("parent", "") == def->value("id", "") && net.value("name", "") == to) {
                if (error) *error = "a signal named '" + to + "' already exists in this module";
                return false;
            }
        const std::string port_id = port->value("id", "");
        port->at("name") = to;
        std::size_t connections = 0;
        for (auto& conn : graph["connections"])
            if (conn.value("owner", "") == port_id) { conn["pin"] = to; ++connections; }
        std::size_t usesites = 0;
        // `graph.value(...)` hands back a temporary copy: iterating it and writing would edit a
        // throw-away object, which is exactly the trap the patch-plan code documents.
        if (graph.contains("usesites") && graph["usesites"].is_array()) {
            for (auto& use : graph["usesites"]) {
                if (!use.is_object()) continue;
                if (use.value("owner", "") != port_id) continue;
                use["pin"] = to;
                ++usesites;
            }
        }
        *effect = {{"def", def->value("id", "")}, {"module", module}, {"from", from},
                   {"to", to}, {"port", port_id},
                   {"connections", std::to_string(connections)},
                   {"usesites", std::to_string(usesites)}};
        return true;
    }
    if (kind == "set_port") {
        const auto module = Arg(intent, "module"), name = Arg(intent, "name");
        Json* def = DefinitionMutable(graph, module);
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        Json* port = nullptr;
        for (const auto& id : def->value("ports", Json::array())) if (auto* candidate = FindMutable(graph, "ports", id.get<std::string>()); candidate && candidate->value("name", "") == name) { port = candidate; break; }
        if (!port) { if (error) *error = "module has no such port"; return false; }
        const auto direction = Arg(intent, "direction", port->value("direction", "input"));
        const int width = std::stoi(Arg(intent, "width", std::to_string(port->value("width", 1))));
        if ((direction != "input" && direction != "output" && direction != "inout") || width < 1) { if (error) *error = "invalid port direction or width"; return false; }
        const int old_width = port->value("width", 1);
        port->at("direction") = direction; port->at("width") = width;
        Json affected = Json::array();
        const std::string port_id = port->value("id", "");
        for (auto& conn : graph["connections"]) {
            if (conn.value("owner", "") == port_id) conn["direction"] = direction;
        }
        for (const auto& inst : graph.value("instances", Json::array())) if (inst.value("module_ref", "") == module) {
            auto* conn = Connection(graph, inst.value("id", ""), name);
            if (!conn) continue;
            conn->at("direction") = direction;
            if (!conn->value("bits", Json::array()).empty() && conn->value("bits", Json::array()).size() != static_cast<size_t>(width)) affected.push_back(inst.value("name", ""));
        }
        *effect = {{"def", def->value("id", "")}, {"module", module}, {"name", name},
                   {"direction", direction}, {"width", std::to_string(width)}, {"previous_width", std::to_string(old_width)}, {"affected", Join(affected)}};
        if (!affected.empty()) issues->push_back(Issue("INST_WIDTH_INCOMPATIBLE", "instances still bind the old width for " + name,
            "warning", port->value("id", ""), group));
        return true;
    }
    if (kind == "set_param") {
        const auto instance_id = Arg(intent, "instance"), name = Arg(intent, "name"), value = Arg(intent, "value");
        Json* inst = FindMutable(graph, "instances", instance_id);
        if (!inst) { if (error) *error = "instance does not exist"; return false; }
        if (!inst->contains("params") || !(*inst)["params"].is_object()) (*inst)["params"] = Json::object();
        const auto old = Text((*inst)["params"].value(name, Json()), "");
        (*inst)["params"][name] = value;
        *effect = {{"instance", instance_id}, {"name", inst->value("name", "")}, {"param", name}, {"value", value}, {"previous", old},
                   {"module_ref", inst->value("module_ref", "")}, {"parent", inst->value("parent", "")},
                   {"def_name", DefinitionName(graph, inst->value("parent", ""))}};
        return true;
    }
    if (kind == "cross_paste") {
        // U5.12: a paste from another project is one draft operation, so its whole
        // closure (definitions, ports, instances) is undone in a single step instead of
        // leaving a half-imported project behind.
        const Json args = intent.value("args", Json::object());
        const Json source = args.value("source_graph", Json::object());
        if (!source.is_object() || source.empty()) {
            if (error) *error = "cross_paste needs the source project graph";
            return false;
        }
        std::vector<std::string> selection;
        for (const auto& item : args.value("selection", Json::array())) {
            if (item.is_string()) selection.push_back(item.get<std::string>());
        }
        // `args` holds JSON values; read them as strings once instead of testing types.
        const std::string source_definition =
            args.contains("source_definition") && args["source_definition"].is_string()
                ? args["source_definition"].get<std::string>()
                : std::string();
        const std::string suffix =
            args.contains("suffix") && args["suffix"].is_string()
                ? args["suffix"].get<std::string>()
                : std::string("_imported");
        const Json plan = PlanCrossProjectPaste(source, source_definition, selection, graph,
                                                suffix);
        if (!plan.value("importable", false)) {
            if (error) {
                const Json refusal = plan.value("refusal", Json::object());
                *error = refusal.value("code", std::string("paste.not_importable")) + ": " +
                         refusal.value("message", std::string("the paste is not possible"));
            }
            return false;
        }
        for (const auto& item : plan.value("definitions", Json::array())) {
            if (!item.is_object() || item.value("action", "") == "reuse") continue;
            const std::string name = item.value("to", "");
            if (Definition(graph, name)) continue;   // already there after a rename clash
            const std::string new_id = StableObjectId("def", {name, "imported"});
            Json ports = Json::array();
            for (const auto& port : item.value("ports", Json::array())) {
                if (!port.is_object()) continue;
                const std::string port_id =
                    StableObjectId("def", {name, "port", port.value("name", "")});
                graph["ports"].push_back({{"id", port_id},
                                          {"name", port.value("name", "")},
                                          {"parent", new_id},
                                          {"direction", port.value("direction", "")},
                                          {"width", port.value("width", 1)},
                                          {"origin", MakeEmptyOrigin()}});
                ports.push_back(port_id);
            }
            graph["defs"].push_back({{"id", new_id},
                                     {"name", name},
                                     {"ports", ports},
                                     {"instances", Json::array()},
                                     {"cells", Json::array()},
                                     {"attrs", Json::object()},
                                     {"file", ""},
                                     {"imported_from", item.value("from", "")},
                                     {"origin", MakeEmptyOrigin()}});
        }
        const std::string target_parent =
            Arg(intent, "parent", graph.value("top", ""));
        Json created = Json::array();
        for (const auto& item : plan.value("instances", Json::array())) {
            if (!item.is_object()) continue;
            const std::string name = item.value("name", "");
            const std::string module = item.value("module_ref", "");
            if (name.empty() || module.empty()) continue;
            const std::string id = StableObjectId("inst", {target_parent, name});
            graph["instances"].push_back({{"id", id},
                                          {"name", name},
                                          {"parent", target_parent},
                                          {"module_ref", module},
                                          {"params", Json::object()},
                                          {"imported", true},
                                          {"origin", MakeEmptyOrigin()}});
            // The definition lists its instances; the layout walks that list.
            for (auto& definition : graph["defs"]) {
                if (!definition.is_object()) continue;
                if (definition.value("id", "") != target_parent) continue;
                definition["instances"].push_back(id);
            }
            // And its ports become pins: a pin exists only as a connection document.
            for (const auto& module_def : graph.value("defs", Json::array())) {
                if (!module_def.is_object()) continue;
                if (module_def.value("name", "") != module) continue;
                for (const auto& port_id : module_def.value("ports", Json::array())) {
                    if (!port_id.is_string()) continue;
                    const Json* port = Find(graph, "ports", port_id.get<std::string>());
                    if (!port) continue;
                    const std::string conn_id = StableObjectId(
                        "def", {DefinitionName(graph, target_parent), "conn",
                                name + "." + port->value("name", "")});
                    if (Find(graph, "connections", conn_id)) continue;
                    graph["connections"].push_back(
                        {{"id", conn_id},
                         {"parent", target_parent},
                         {"owner", id},
                         {"pin", port->value("name", "")},
                         {"direction", port->value("direction", "input")},
                         {"net_ids", Json::array()},
                         {"bits", Json::array()},
                         {"expr", ""},
                         {"origin", MakeEmptyOrigin()}});
                }
            }
            created.push_back({{"id", id}, {"name", name}, {"module", module}});
        }
        *effect = {{"instances", created},
                   {"definitions", plan["definitions"]},
                   {"remap", plan["remap"]},
                   {"counts", plan["counts"]},
                   {"source_definition", source_definition},
                   {"imported", "1"}};
        for (const auto& item : plan["definitions"]) {
            if (item.value("action", "") != "rename") continue;
            issues->push_back(Issue("IMPORT_RENAMED",
                                    item.value("from", std::string()) + " was renamed to " +
                                        item.value("to", std::string()) +
                                        " because the target already defines that name",
                                    "warning", "", group));
        }
        return true;
    }
    if (kind == "bind_port") {
        // U5.3: binding a port means the signal inside the definition that this port
        // carries.  The net is found by id or by name, and created only when it does not
        // exist yet - a bind never guesses which existing net was meant.
        const auto module = Arg(intent, "module"), port = Arg(intent, "port");
        const auto signal = Arg(intent, "signal");
        const Json* def = Definition(graph, module);
        if (!def) { if (error) *error = "module definition does not exist"; return false; }
        const std::string parent = def->value("id", "");
        std::string port_id, direction;
        int width = 0;
        for (const auto& id : def->value("ports", Json::array())) {
            if (!id.is_string()) continue;
            const Json* candidate = Find(graph, "ports", id.get<std::string>());
            if (!candidate) continue;
            if (candidate->value("name", "") != port &&
                candidate->value("id", "") != port) continue;
            port_id = candidate->value("id", "");
            direction = candidate->value("direction", "");
            width = candidate->value("width", 0);
        }
        if (port_id.empty()) { if (error) *error = "the definition has no port " + port; return false; }
        if (direction == "inout") {
            // An inout cannot be bound here: the direction of data is not known at this
            // level, and pretending otherwise would invent a drive.
            if (error) *error = "bind.inout_unsupported: " + port +
                                " is inout, so binding it would invent a direction";
            return false;
        }
        if (signal.empty()) { if (error) *error = "bind_port needs a signal"; return false; }
        std::string net_id = FindNetByName(graph, parent, signal);
        bool created = false;
        if (net_id.empty()) {
            net_id = StableObjectId("def", {DefinitionName(graph, parent), "net", signal});
            graph["nets"].push_back({{"id", net_id}, {"parent", parent}, {"name", signal},
                                     {"width", width > 0 ? width : 1},
                                     {"bits", Json::array()},
                                     {"hide_name", false},
                                     {"origin", MakeEmptyOrigin()}});
            created = true;
        }
        const Json* net_doc = Find(graph, "nets", net_id);
        if (!net_doc) { if (error) *error = "the net document is missing"; return false; }
        Json* target = Connection(graph, port_id, port);
        if (!target) {
            target = Connection(graph, port_id, port_id);
        }
        if (!target) { if (error) *error = "the port has no boundary connection"; return false; }
        const int net_width = net_doc->value("width", 1);
        if (width > 0 && net_width != width) {
            if (error) *error = "the signal is " + std::to_string(net_width) +
                                " bits but the port is " + std::to_string(width);
            return false;
        }
        const Json before_nets = target->value("net_ids", Json::array());
        Json bits = Json::array(), nets = Json::array();
        const int count = width > 0 ? width : net_width;
        for (int index = 0; index < count; ++index) {
            bits.push_back(index);
            nets.push_back(net_id);
        }
        target->at("bits") = bits;
        target->at("net_ids") = nets;
        *effect = {{"module", def->value("name", "")}, {"port", port},
                   {"port_id", port_id}, {"direction", direction},
                   {"signal", net_doc->value("name", "")}, {"net_id", net_id},
                   {"created_net", created ? "1" : "0"},
                   {"width", std::to_string(count)},
                   {"before_nets", Join(before_nets)}, {"after_nets", Join(nets)},
                   {"bound", "1"}};
        issues->push_back(Issue("PORT_BOUND",
                                port + " now carries " + net_doc->value("name", "") +
                                    (created ? " (net created)" : ""),
                                "info", target->value("id", ""), group));
        return true;
    }
    if (kind == "set_constant") {
        // U5.4: tie a consuming pin to 1'b0 or 1'b1 by referencing the synthetic
        // constant net.  A wider pin gets the same constant bit on every position,
        // which is exactly how a constant assignment reaches a bus.
        const auto owner = Arg(intent, "owner"), pin = Arg(intent, "pin");
        const auto value = Arg(intent, "value");
        if (value != "0" && value != "1") {
            if (error) *error = "the constant must be '0' or '1'";
            return false;
        }
        Json* target = Connection(graph, owner, pin);
        if (!target) { if (error) *error = "the pin does not exist"; return false; }
        if (IsDriver(graph, *target)) {
            if (error) *error = "a driving pin cannot be tied to a constant";
            return false;
        }
        const std::string parent = target->value("parent", "");
        const std::string def_name = DefinitionName(graph, parent);
        const std::string net_name = std::string("1'b") + value;
        const std::string net_id = StableObjectId("def", {def_name, "const", value});
        const int bit = value == "1" ? -2 : -1;
        bool exists = false;
        for (const auto& net : graph.value("nets", Json::array())) {
            if (net.value("id", "") == net_id) { exists = true; break; }
        }
        if (!exists) {
            graph["nets"].push_back({{"id", net_id}, {"parent", parent},
                                     {"name", net_name}, {"width", 1},
                                     {"bits", Json::array({bit})},
                                     {"hide_name", true},
                                     {"origin", MakeEmptyOrigin()}});
        }
        const int width = static_cast<int>(target->value("bits", Json::array()).size());
        Json bits = Json::array(), nets = Json::array();
        const int count = width > 0 ? width : 1;
        for (int index = 0; index < count; ++index) {
            bits.push_back(bit);
            nets.push_back(net_id);
        }
        const Json before_bits = target->value("bits", Json::array());
        const Json before_nets = target->value("net_ids", Json::array());
        target->at("bits") = bits;
        target->at("net_ids") = nets;
        *effect = {{"owner", owner}, {"owner_name", OwnerName(graph, owner)},
                   {"pin", pin}, {"value", value}, {"net", net_name},
                   {"net_id", net_id}, {"width", std::to_string(count)},
                   {"before_bits", BitsKey(before_bits)},
                   {"before_nets", Join(before_nets)},
                   {"after_bits", BitsKey(bits)}, {"after_nets", Join(nets)},
                   {"constant", net_name}};
        issues->push_back(Issue("CONSTANT_DRIVE",
                                OwnerName(graph, owner) + "." + pin + " is tied to " +
                                    net_name,
                                "info", target->value("id", ""), group));
        return true;
    }
    if (kind == "set_sequential_pin") {
        // U5.6: a sequential pin (D/EN/RST/CLK) is edited by its own intent, which knows
        // what it is touching: the cell must be sequential, the pin must exist, and the
        // report states the clock domain the edit lands in.  A general connection edit
        // into these pins is refused below, because it cannot say any of that.
        const auto cell_id = Arg(intent, "cell"), pin = Arg(intent, "pin");
        const auto net_key = Arg(intent, "net");
        Json* cell = FindMutable(graph, "cells", cell_id);
        if (!cell) { if (error) *error = "sequential cell does not exist"; return false; }
        const std::string type = cell->value("cell_type", "");
        const bool sequential = type.rfind("$d", 0) == 0 || type.rfind("$sr", 0) == 0 ||
                                type.rfind("$dlatch", 0) == 0;
        if (!sequential) {
            if (error) *error = "seq.not_sequential: " + type + " is not a sequential cell";
            return false;
        }
        Json* target = Connection(graph, cell_id, pin);
        if (!target) {
            if (error) *error = "the sequential cell has no pin " + pin;
            return false;
        }
        if (net_key.empty()) { if (error) *error = "set_sequential_pin needs a net"; return false; }
        const std::string parent = cell->value("parent", "");
        // The net may be named by id or by display name; an ambiguous name is refused
        // rather than guessed, exactly like a rewire.
        std::string net_id;
        for (const auto& net : graph.value("nets", Json::array())) {
            if (net.value("parent", "") != parent) continue;
            const std::string id = net.value("id", "");
            const std::string name = net.value("name", "");
            if (id != net_key && name != net_key) continue;
            if (!net_id.empty() && net_id != id) {
                if (error) *error = "the net name is ambiguous; pass its object id";
                return false;
            }
            net_id = id;
        }
        if (net_id.empty()) { if (error) *error = "no net with that id or name in the definition"; return false; }
        const Json* net_doc = Find(graph, "nets", net_id);
        if (!net_doc) { if (error) *error = "the net document is missing"; return false; }
        const Json net_bits = net_doc->value("bits", Json::array());
        if (net_bits.size() != target->value("bits", Json::array()).size()) {
            if (error) *error = "the net width does not match the pin width";
            return false;
        }
        // The clock domain this edit lands in, so the report can name it.
        std::string clock;
        for (const auto& net : graph.value("nets", Json::array())) {
            if (net.value("id", "") != net_id) continue;
            if (pin == "CLK" || pin == "C") clock = net.value("name", "");
        }
        if (clock.empty()) {
            if (const Json* clock_conn = Connection(graph, cell_id, "CLK")) {
                for (const auto& other : graph.value("nets", Json::array())) {
                    const Json ids = clock_conn->value("net_ids", Json::array());
                    if (ids.empty()) break;
                    if (other.value("id", "") == ids[0].get<std::string>()) {
                        clock = other.value("name", "");
                    }
                }
            }
            if (clock.empty()) {
                if (const Json* clock_conn = Connection(graph, cell_id, "C")) {
                    const Json ids = clock_conn->value("net_ids", Json::array());
                    if (!ids.empty()) {
                        for (const auto& other : graph.value("nets", Json::array())) {
                            if (other.value("id", "") == ids[0].get<std::string>()) {
                                clock = other.value("name", "");
                            }
                        }
                    }
                }
            }
        }
        const Json before_bits = target->value("bits", Json::array());
        Json bits = Json::array(), nets = Json::array();
        for (const auto& bit : net_bits) {
            bits.push_back(bit);
            nets.push_back(net_id);
        }
        target->at("bits") = bits;
        target->at("net_ids") = nets;
        *effect = {{"cell", cell_id}, {"cell_type", type}, {"name", cell->value("name", "")},
                   {"pin", pin}, {"net", net_doc->value("name", "")}, {"net_id", net_id},
                   {"clock", clock}, {"domain", clock.empty() ? "unknown" : clock},
                   {"before_bits", BitsKey(before_bits)},
                   {"after_bits", BitsKey(bits)}, {"sequential", "1"}};
        issues->push_back(Issue("SEQUENTIAL_PIN_EDIT",
                                cell->value("name", "") + "." + pin + " set to " +
                                    net_doc->value("name", "") +
                                    (clock.empty() ? " (clock unknown)"
                                                   : " in clock domain " + clock),
                                "info", target->value("id", ""), group));
        return true;
    }
    if (kind == "replace_operator") {
        const std::map<std::string, std::string> operators = {{"+", "$add"}, {"-", "$sub"}, {"&", "$and"}, {"|", "$or"},
            {"^", "$xor"}, {"*", "$mul"}, {"/", "$div"}, {"%", "$mod"}, {"<<", "$shl"}, {">>", "$shr"},
            {"==", "$eq"}, {"!=", "$ne"}, {"<", "$lt"}, {"<=", "$le"}, {">", "$gt"}, {">=", "$ge"}};
        const auto cell_id = Arg(intent, "cell"), op = Arg(intent, "op");
        Json* cell = FindMutable(graph, "cells", cell_id);
        if (!cell) { if (error) *error = "cell does not exist"; return false; }
        auto old = std::find_if(operators.begin(), operators.end(), [&](const auto& item) { return item.second == cell->value("cell_type", ""); });
        // sg_draft reports CELL_SHARED_NODE when one merged operator output feeds
        // several *named* source signals (the same cell instantiated into more than
        // one assign). Hidden `$` nets and aliases must not count, otherwise every
        // fan-out looks merged.
        std::set<std::string> named_outputs;
        const std::string cell_output_bits = BitsKey(cell->value("bits", Json::array()));
        for (const auto& conn : graph.value("connections", Json::array())) {
            if (conn.value("parent", "") != cell->value("parent", "")) continue;
            if (conn.value("owner", "") == cell_id) continue;
            for (const auto& net : conn.value("net_ids", Json::array())) {
                const Json* net_doc = Find(graph, "nets", net.is_string() ? net.get<std::string>() : "");
                if (!net_doc || net_doc->value("hide_name", false)) continue;
                const std::string name = net_doc->value("name", "");
                if (name.empty() || name[0] == '$') continue;
                named_outputs.insert(name);
            }
        }
        if (cell->value("origins", Json::array()).size() > 1 && named_outputs.size() > 1)
            issues->push_back(Issue("CELL_SHARED_NODE",
                "cell " + cell->value("name", "") +
                    " merges several source sites; only the selected branch changes",
                "info", cell_id, group));
        // The wire contract (sg_session.intent_from_json -> sg_draft.ALLOWED_OPS)
        // names the *source* operator (`&`, `|`, `^`, ...); the graph stores the
        // Yosys cell type (`$and`, `$or`, ...). Both spellings are accepted, and
        // the stored intent always carries the cell type.
        auto replacement = operators.find(op);
        if (replacement == operators.end())
            replacement = std::find_if(operators.begin(), operators.end(),
                                       [&](const auto& item) { return item.second == op; });
        if (old == operators.end() || replacement == operators.end()) { if (error) *error = "operator is outside the supported set"; return false; }
        if (old->second == replacement->second) { if (error) *error = "operator already has the requested value"; return false; }
        const Json saved = *cell;
        const std::string branch = Arg(intent, "branch");
        const std::string parent_id = saved.value("parent", "");
        const std::string parent_name = DefinitionName(graph, parent_id);
        if (saved.value("source_unknown", true)) { if (error) *error = "operator has no source location"; return false; }
        if (saved.value("source_ambiguous", false) && branch.empty()) { if (error) *error = "operator merges several source sites; select a branch"; return false; }
        std::vector<std::pair<std::string, std::string>> driven;
        for (const auto& conn : graph.value("connections", Json::array())) {
            if (conn.value("owner", "") != cell_id || conn.value("parent", "") != parent_id || !IsDriver(graph, conn)) continue;
            for (const auto& net_id_json : conn.value("net_ids", Json::array())) {
                const std::string net_id = Text(net_id_json);
                if (const auto* net = Find(graph, "nets", net_id)) {
                    const auto item = std::make_pair(net->value("name", ""), net_id);
                    if (std::find(driven.begin(), driven.end(), item) == driven.end()) driven.push_back(item);
                }
            }
        }
        std::vector<std::string> driven_names;
        for (const auto& item : driven) if (!item.first.empty() &&
            std::find(driven_names.begin(), driven_names.end(), item.first) == driven_names.end()) driven_names.push_back(item.first);
        if (!branch.empty() && std::find(driven_names.begin(), driven_names.end(), branch) == driven_names.end()) {
            if (error) *error = "selected branch is not driven by the operator";
            return false;
        }
        *effect = {{"cell", cell_id}, {"name", saved.value("name", "")}, {"old_op", old->first}, {"new_op", op},
                   {"branch", branch}, {"branches", Join(driven_names)}, {"parent", parent_id},
                   {"def_name", parent_name}};
        if (!branch.empty() && driven_names.size() > 1) {
            const auto selected = std::find_if(driven.begin(), driven.end(), [&](const auto& item) { return item.first == branch; });
            if (selected == driven.end()) { if (error) *error = "selected branch has no unique output net"; return false; }
            const Json* source_net = Find(graph, "nets", selected->second);
            if (!source_net) { if (error) *error = "selected branch net is missing"; return false; }
            std::vector<Json> original_connections;
            int maximum_bit = -1;
            for (const auto& net : graph.value("nets", Json::array())) if (net.value("parent", "") == parent_id)
                for (const auto& bit : net.value("bits", Json::array())) if (bit.is_number_integer()) maximum_bit = std::max(maximum_bit, bit.get<int>());
            for (const auto& conn : graph.value("connections", Json::array())) if (conn.value("parent", "") == parent_id) {
                for (const auto& bit : conn.value("bits", Json::array())) if (bit.is_number_integer()) maximum_bit = std::max(maximum_bit, bit.get<int>());
                if (conn.value("owner", "") == cell_id) original_connections.push_back(conn);
            }
            const auto branch_bits = source_net->value("bits", Json::array());
            if (branch_bits.empty()) { if (error) *error = "selected branch net has no bits"; return false; }
            size_t output_count = 0;
            for (const auto& conn : original_connections) if (IsDriver(graph, conn)) ++output_count;
            if (output_count != 1) { if (error) *error = "branch-specific operator split requires exactly one output pin"; return false; }
            Json new_bits = Json::array();
            for (size_t i = 0; i < branch_bits.size(); ++i) new_bits.push_back(++maximum_bit);
            const std::string new_net_id = StableObjectId("net", {parent_name, "split", branch, saved.value("name", "")});
            Json split_net = *source_net;
            split_net["id"] = new_net_id; split_net["bits"] = new_bits;
            graph["nets"].push_back(split_net);

            const std::string new_cell_name = saved.value("name", "") + "$" + branch;
            const std::string new_cell_id = StableObjectId("cell", {parent_name, "split", saved.value("name", ""), branch});
            Json split_cell = saved; split_cell["id"] = new_cell_id; split_cell["name"] = new_cell_name;
            split_cell["cell_type"] = replacement->second;
            graph["cells"].push_back(split_cell);
            if (auto* definition = DefinitionMutable(graph, parent_id)) definition->at("cells").push_back(new_cell_id);

            Json cloned_connections = Json::array();
            for (auto& conn : graph["connections"]) {
                if (conn.value("parent", "") != parent_id) continue;
                const std::string owner_id = conn.value("owner", "");
                if (owner_id == cell_id && IsDriver(graph, conn)) {
                    const auto cloned_id = StableObjectId("def", {parent_name, "conn", new_cell_name + "." + conn.value("pin", "")});
                    Json cloned = conn; cloned["id"] = cloned_id; cloned["owner"] = new_cell_id;
                    cloned["bits"] = new_bits; cloned["net_ids"] = Json::array();
                    for (size_t i = 0; i < new_bits.size(); ++i) cloned["net_ids"].push_back(new_net_id);
                    cloned_connections.push_back(std::move(cloned));
                } else if (owner_id == cell_id && !IsDriver(graph, conn)) {
                    Json cloned = conn;
                    cloned["id"] = StableObjectId("def", {parent_name, "conn", new_cell_name + "." + conn.value("pin", "")});
                    cloned["owner"] = new_cell_id;
                    cloned_connections.push_back(std::move(cloned));
                } else if (const auto* port = Find(graph, "ports", owner_id);
                           port && port->value("name", "") == branch && conn.value("direction", "") == "output") {
                    conn["bits"] = new_bits; conn["net_ids"] = Json::array();
                    for (size_t i = 0; i < new_bits.size(); ++i) conn["net_ids"].push_back(new_net_id);
                }
            }
            for (auto& cloned : cloned_connections) graph["connections"].push_back(std::move(cloned));
            (*effect)["split"] = "1"; (*effect)["new_cell"] = new_cell_name;
            issues->push_back(Issue("CELL_SPLIT", saved.value("name", "") + " split at branch " + branch +
                "; only the selected branch receives the replacement operator", "info", new_cell_id, group));
            ResyncUseSites(graph);
            return true;
        }
        cell->at("cell_type") = replacement->second;
        return true;
    }
    if (kind == "rewire_use_site") {
        const auto cell_id = Arg(intent, "cell"), operand = Arg(intent, "operand"), signal = Arg(intent, "signal");
        const auto* cell = Find(graph, "cells", cell_id);
        if (!cell) { if (error) *error = "cell does not exist"; return false; }
        const auto parent = cell->value("parent", "");
        std::string old_net_id = FindNetByName(graph, parent, operand), new_net_id = FindNetByName(graph, parent, signal);
        const auto* old_net = Find(graph, "nets", old_net_id); const auto* new_net = Find(graph, "nets", new_net_id);
        if (!old_net || !new_net) { if (error) *error = "signal is absent or ambiguous in this definition; select its object id"; return false; }
        const std::string selected_site = Arg(intent, "use_site");
        std::string selected_connection = Arg(intent, "connection");
        const std::string selected_pin = Arg(intent, "pin");
        std::int64_t selected_bit = -1;
        Json expected_bit;
        if (!selected_site.empty()) {
            const Json* site = Find(graph, "usesites", selected_site);
            if (!site || site->value("owner", "") != cell_id ||
                site->value("parent", "") != parent || site->value("net", "") != old_net_id ||
                site->value("direction", "") != "input") {
                if (error) *error = "use site does not identify the selected cell input and signal";
                return false;
            }
            const std::string connection = site->value("connection", "");
            if (connection.empty() || (!selected_connection.empty() && selected_connection != connection)) {
                if (error) *error = "use site does not resolve to the selected connection";
                return false;
            }
            selected_connection = connection;
            const auto index = site->find("bit_index");
            if (index == site->end() || !index->is_number_integer() || !site->contains("bit")) {
                if (error) *error = "use site has no reliable bit position";
                return false;
            }
            selected_bit = index->get<std::int64_t>();
            expected_bit = site->at("bit");
        }
        Json* target = nullptr;
        for (auto& conn : graph["connections"]) if (conn.value("owner", "") == cell_id && conn.value("direction", "") == "input") {
            if ((!selected_connection.empty() && conn.value("id", "") != selected_connection) ||
                (!selected_pin.empty() && conn.value("pin", "") != selected_pin)) continue;
            const auto nets = conn.value("net_ids", Json::array());
            if (std::find(nets.begin(), nets.end(), Json(old_net_id)) == nets.end()) continue;
            if (target) { if (error) *error = "signal is used by multiple input pins; select a connection or use site"; return false; }
            target = &conn;
        }
        if (!target) { if (error) *error = "cell has no input pin using the selected signal"; return false; }
        if (!selected_site.empty()) {
            const auto destination_bits = target->value("bits", Json::array());
            const auto destination_nets = target->value("net_ids", Json::array());
            const auto source_bits = new_net->value("bits", Json::array());
            if (selected_bit < 0 || static_cast<std::size_t>(selected_bit) >= destination_bits.size() ||
                destination_bits.size() != destination_nets.size() ||
                destination_bits[static_cast<std::size_t>(selected_bit)] != expected_bit ||
                destination_nets[static_cast<std::size_t>(selected_bit)] != old_net_id) {
                if (error) *error = "the selected use site is stale or its bit is invalid";
                return false;
            }
            std::size_t source_index = 0;
            const std::string source_offset = Arg(intent, "signal_bit_index");
            if (!source_offset.empty()) {
                const auto parsed = std::from_chars(source_offset.data(),
                                                    source_offset.data() + source_offset.size(), source_index);
                if (parsed.ec != std::errc{} || parsed.ptr != source_offset.data() + source_offset.size()) {
                    if (error) *error = "signal_bit_index must be a nonnegative connection offset";
                    return false;
                }
            } else if (source_bits.size() != 1) {
                if (error) *error = "select signal_bit_index for a multi-bit source";
                return false;
            }
            if (source_index >= source_bits.size()) {
                if (error) *error = "signal_bit_index is outside the source signal";
                return false;
            }
            const auto offset = static_cast<std::size_t>(selected_bit);
            *effect = {{"cell", cell_id}, {"name", cell->value("name", "")},
                       {"operand", operand}, {"signal", signal}, {"parent", parent},
                       {"def_name", DefinitionName(graph, parent)},
                       {"cell_type", cell->value("cell_type", "")},
                       {"pin", target->value("pin", "")}, {"connection", selected_connection},
                       {"use_site", selected_site}, {"bit_index", offset},
                       {"signal_bit_index", source_index}, {"old_bit", expected_bit},
                       {"new_bit", source_bits[source_index]}, {"scope", "single-bit"}};
            target->at("bits")[offset] = source_bits[source_index];
            target->at("net_ids")[offset] = new_net_id;
            ResyncUseSites(graph);
            return true;
        }
        const auto target_nets = target->value("net_ids", Json::array());
        for (const auto& net_id : target_nets) if (net_id != old_net_id) {
            if (error) *error = "input pin contains multiple signals; whole-pin rewiring would change unrelated bits";
            return false;
        }
        if (target->value("bits", Json::array()).size() != new_net->value("bits", Json::array()).size()) { if (error) *error = "signal widths do not match"; return false; }
        *effect = {{"cell", cell_id}, {"name", cell->value("name", "")}, {"operand", operand}, {"signal", signal},
                   {"parent", parent}, {"def_name", DefinitionName(graph, parent)}, {"cell_type", cell->value("cell_type", "")},
                   {"pin", target->value("pin", "")}, {"connection", target->value("id", "")},
                   {"use_site", selected_site}, {"branch", Arg(intent, "branch")}, {"branches", Arg(intent, "branches")}};
        target->at("net_ids") = Json::array();
        for (size_t i = 0; i < new_net->value("bits", Json::array()).size(); ++i) target->at("net_ids").push_back(new_net_id);
        target->at("bits") = new_net->value("bits", Json::array());
        ResyncUseSites(graph); return true;
    }
    if (kind == "split_definition") {
        const auto instance_id = Arg(intent, "instance"), new_name = Arg(intent, "new_name"), file = Arg(intent, "file");
        Json* inst = FindMutable(graph, "instances", instance_id);
        if (!inst) { if (error) *error = "instance does not exist"; return false; }
        const std::string old_name = inst->value("module_ref", "");
        Json* target = DefinitionMutable(graph, old_name);
        if (!target) { if (error) *error = "instance module definition is missing"; return false; }
        if (target->value("kind", "def") == "specialization" || !target->value("cells", Json::array()).empty() || !target->value("instances", Json::array()).empty()) {
            if (error) *error = "split_definition supports only non-specialized leaf definitions"; return false;
        }
        for (const auto& def : graph.value("defs", Json::array())) if (def.value("name", "") == new_name) { if (error) *error = "module name already exists"; return false; }
        int users = 0; for (const auto& user : graph.value("instances", Json::array())) if (user.value("module_ref", "") == old_name) ++users;
        Json* parent = DefinitionMutable(graph, inst->value("parent", ""));
        const std::string parent_name = parent ? parent->value("name", "") : "";
        const std::string new_def_id = users > 1 ? StableObjectId("def", {new_name}) : target->value("id", "");
        Json port_ids = Json::array();
        if (users > 1) {
            const Json old_ports = target->value("ports", Json::array());
            Json cloned_boundary_connections = Json::array();
            for (const auto& old_id : old_ports) {
                const auto* old_port = Find(graph, "ports", old_id.get<std::string>()); if (!old_port) continue;
                Json new_port = *old_port;
                const auto new_port_id = StableObjectId("def", {new_name, "port", old_port->value("name", "")});
                new_port["id"] = new_port_id; new_port["origin"] = MakeEmptyOrigin();
                graph["ports"].push_back(new_port); port_ids.push_back(new_port_id);
                if (const auto* boundary = Connection(graph, old_id.get<std::string>(), old_port->value("name", ""))) {
                    Json cloned = *boundary;
                    cloned["id"] = StableObjectId("def", {new_name, "conn", old_port->value("name", "") + "@port"});
                    cloned["parent"] = new_def_id; cloned["owner"] = new_port_id; cloned["origin"] = MakeEmptyOrigin();
                    cloned_boundary_connections.push_back(std::move(cloned));
                }
            }
            graph["defs"].push_back({{"id", new_def_id}, {"name", new_name}, {"file", file.empty() ? target->value("file", "") : file},
                {"origin", MakeEmptyOrigin()}, {"ports", port_ids}, {"instances", Json::array()}, {"cells", Json::array()},
                {"attrs", Json::object()}, {"kind", "def"}, {"base_name", ""}});
            for (auto& connection : cloned_boundary_connections) graph["connections"].push_back(std::move(connection));
        } else {
            target->at("name") = new_name;
            target->at("file") = file.empty() ? target->value("file", "") : file;
        }
        inst->at("module_ref") = new_name; inst->at("specialization") = "";
        *effect = {{"instance", instance_id}, {"name", inst->value("name", "")}, {"module", old_name},
                   {"new_name", new_name}, {"file", file}, {"shared", users > 1 ? "1" : "0"},
                   {"def", new_def_id}, {"parent", parent_name}, {"def_name", parent_name}};
        issues->push_back(Issue("DEF_SPLIT", "selected instance now uses isolated module " + new_name,
                                "info", new_def_id, group));
        return true;
    }
    if (kind == "paste_selection") {
        // U5.10: a paste is a draft operation, so it gets the same inverse and issue
        // handling as every other edit instead of being a second write path.
        // `Arg` returns a string, so the selection list is read from the raw args.
        const auto parent = Arg(intent, "parent", graph.value("top", ""));
        const auto prefix = Arg(intent, "prefix", "p_");
        Json ids = Json::array();
        const Json args = intent.value("args", Json::object());
        if (args.is_object() && args.contains("selection") &&
            args["selection"].is_array()) {
            for (const auto& item : args["selection"]) {
                if (item.is_string()) ids.push_back(item.get<std::string>());
            }
        }
        if (ids.empty()) { if (error) *error = "paste_selection needs a selection"; return false; }
        const Json* parent_def = Definition(graph, parent);
        if (!parent_def) { if (error) *error = "the parent definition does not exist"; return false; }
        std::vector<std::string> names;
        for (const auto& item : ids) names.push_back(item.get<std::string>());
        const Json plan = PlanPaste(graph, parent, names, prefix);
        if (!plan.value("ok", false)) {
            if (error) *error = plan["refusal"].value("message", "the paste plan failed");
            return false;
        }
        const Json applied = ApplyPaste(graph, plan);
        if (!applied.value("ok", false)) {
            if (error) *error = applied["refusal"].value("message", "the paste failed");
            return false;
        }
        // The applied document replaces the draft graph; the inverse is the graph the
        // draft already had, which the transaction layer restores.
        const Json next = applied["graph"];
        graph = next;
        *effect = {{"kind", "paste_selection"},
                   {"instances", applied["created"]["instances"]},
                   {"nets", applied["created"]["nets"]},
                   {"unconnected", applied["unconnected"]},
                   {"counts", applied["counts"]},
                   {"parent", parent}};
        for (const auto& item : applied["unconnected"]) {
            issues->push_back(Issue("PASTE_BOUNDARY_OPEN",
                                    "pasted pin " + item.value("instance", "") + "." +
                                        item.value("net", "") +
                                        " is left unconnected: a name is not a connection",
                                    "info", item.value("instance", ""), group));
        }
        return true;
    }
    if (error) *error = "operation is not implemented in the C++ draft engine: " + kind;
    return false;
}

void RefreshIssues(DraftModel* draft, const Json& operation_issues) {
    draft->issues = GraphIssues(draft->graph);
    for (const auto& op : draft->ops) for (const auto& issue : op.value("issues", Json::array())) {
        if (issue.value("code", "") == "PIN_DANGLING") {
            const auto* connection = Find(draft->graph, "connections", issue.value("obj", ""));
            if (connection && !connection->value("bits", Json::array()).empty()) continue;
        }
        draft->issues.push_back(issue);
    }
    (void)operation_issues;
}
}  // namespace

void InitDraft(DraftModel* draft, const Json& base_graph) {
    draft->base_graph = base_graph;
    draft->graph = base_graph;
    draft->ops = Json::array(); draft->redo = Json::array();
    draft->issues = GraphIssues(base_graph); draft->revision = 0; draft->op_seq = 0;
    draft->graph_snapshot.reset();
    draft->history.clear(); draft->redo_history.clear();
}

// The GUI/CLI wire shape is a *flat* document (sg_session.intent_from_json):
//   {"kind":"connect","owner":"u1","pin":"a","src_owner":"u2","src_pin":"y", ...}
// where object references may be names or ids inside `parent`. The internal
// intent shape used for persistence keeps them under "args". Accepting both here
// keeps one validation path for the engine, the scripted driver and the GUI.
bool NormalizeIntent(const Json& graph, Json* intent, std::string* error) {
    if (!intent->is_object()) {
        if (error) *error = "an edit intent must be a JSON object";
        return false;
    }
    Json args = intent->value("args", Json::object());
    const Json flat = *intent;
    for (const auto* key : {"owner", "target_owner", "pin", "src_owner", "source_owner",
                            "src_pin", "parent", "dst_bits", "src_bits", "instance", "module",
                            "name", "direction", "width", "cascade", "file", "new_name",
                            "shared", "cell", "operand", "signal", "branch", "value",
                            // U5.10/U5.6: the list-valued and prefixed arguments, so a
                            // caller that writes a flat intent (the GUI does) is not
                            // silently stripped of them.
                            "selection", "prefix", "net", "aspect", "scope"})
        if (args.value(key, Json()).is_null() && flat.contains(key) && !flat.at(key).is_null())
            args[key] = flat.at(key);
    if (args.value("owner", Json()).is_null() && args.contains("target_owner"))
        args["owner"] = args.at("target_owner");
    if (args.value("src_owner", Json()).is_null() && args.contains("source_owner"))
        args["src_owner"] = args.at("source_owner");

    // Resolve names to ids inside the target definition, like owner_id() does.
    std::string parent = Text(args.value("parent", Json()), graph.value("top", ""));
    if (const auto* definition = Definition(graph, parent)) parent = definition->value("id", "");
    auto resolve = [&](const char* key) -> bool {
        if (!args.contains(key) || !args.at(key).is_string()) return true;
        const std::string value = args.at(key).get<std::string>();
        if (value.empty()) return true;
        for (const auto* table : {"instances", "cells", "ports"})
            if (const auto* item = Find(graph, table, value)) {
                if (item->value("parent", parent) != parent && std::string(table) != std::string("ports")) {
                    if (const auto* definition = Definition(graph, parent)) {
                        bool listed = false;
                        for (const auto& id : definition->value("instances", Json::array()))
                            if (id == value) listed = true;
                        for (const auto& id : definition->value("cells", Json::array()))
                            if (id == value) listed = true;
                        if (!listed) {
                            if (error) *error = "object " + value + " is not in this definition";
                            return false;
                        }
                    }
                }
                args[key] = value;
                return true;
            }
        for (const auto* table : {"instances", "cells"})
            for (const auto& item : graph.value(table, Json::array()))
                if (item.value("name", "") == value && item.value("parent", "") == parent) {
                    args[key] = item.value("id", "");
                    return true;
                }
        if (const auto* definition = Definition(graph, parent))
            for (const auto& id : definition->value("ports", Json::array()))
                if (const auto* port = Find(graph, "ports", id.get<std::string>()))
                    if (port->value("name", "") == value) {
                        args[key] = id.get<std::string>();
                        return true;
                    }
        if (error) *error = "no instance, cell or port named '" + value + "' in this definition";
        return false;
    };
    for (const auto* key : {"owner", "src_owner", "instance"})
        if (!resolve(key)) return false;
    (*intent)["args"] = args;
    (*intent)["parent"] = parent;

    // Safety rules the Python oracle enforces while building the intent: a
    // synthesized cell pin is not a module port and cannot be edited this way.
    const std::string kind = intent->value("kind", "");
    const std::string owner = Text(args.value("owner", Json())) + Text(args.value("instance", Json())) +
                              Text(args.value("cell", Json()));
    const bool owner_is_cell = Find(graph, "cells", owner) != nullptr;
    if (owner_is_cell && kind == "disconnect") {
        if (error) *error = "disconnecting a synthesized cell input is not yet supported for RTL writeback";
        return false;
    }
    if (owner_is_cell && kind == "delete_instance") {
        if (error) *error = "deleting a synthesized logic cell is not yet supported; only module instances can be deleted";
        return false;
    }
    return true;
}

// The operations this build can apply. One list, used by the single-intent path and by the
// composite path: a composite is an ordered group of single intents, so an operation allowed
// on its own is allowed inside one. The two lists drifted apart once, and the composite path
// silently refused five operations that the single path accepted.
const std::set<std::string>& EditableKinds() {
    static const std::set<std::string> kinds = {
        "connect", "disconnect", "delete_instance", "add_instance", "add_module",
        "delete_module", "add_port", "delete_port", "set_port", "rename_port", "set_param",
        "replace_operator", "rewire_use_site", "split_definition", "paste_selection",
        "set_constant", "set_sequential_pin", "bind_port", "cross_paste"};
    return kinds;
}

bool ApplyIntent(DraftModel* draft, const Json& intent_document, std::string* error) {
    if (!draft || !intent_document.is_object()) { if (error) *error = "edit intent must be an object"; return false; }
    // Accept both wire shapes (flat GUI document and the nested persisted intent)
    // and resolve name references to object ids before any validation runs.
    Json normalized = intent_document;
    if (!NormalizeIntent(draft->graph, &normalized, error)) return false;
    const Json& intent = normalized;
    const auto kind = intent.value("kind", "");
    if (kind.empty()) { if (error) *error = "edit intent kind is required"; return false; }
    const auto base_revision = intent.value("base_revision", -1);
    if (base_revision >= 0 && static_cast<std::uint64_t>(base_revision) != draft->revision) {
        if (error) *error = "stale draft revision"; return false;
    }
    if (!CheckReferences(draft->graph, intent, error) || !CheckExpected(draft->graph, intent, error)) return false;
    if (!EditableKinds().count(kind)) { if (error) *error = "operation is refused or not implemented in this support matrix: " + kind; return false; }
    // The operation is applied to the draft's own graph. Nothing is copied first: if it
    // fails halfway the graph is rebuilt by replaying the operations already recorded, which
    // is the rare path, while a copy here would cost 49 ms on every edit.
    Json effect, issues;
    if (!ApplyOperation(draft->graph, intent, &effect, &issues, error)) {
        std::string replay_error;
        if (!RewindDraft(draft, draft->history.size(), &replay_error)) {
            if (error) *error = "the edit failed and the draft could not be restored: " + replay_error;
        }
        return false;
    }
    const std::string base_version = draft->base_graph.value("version", "");
    const std::string op_id = StableObjectId("op", {base_version, std::to_string(draft->op_seq), kind, "single"});
    // `inverse.restore_hash` used to hold a digest of the pre-edit graph. Nothing ever read
    // it, and computing it meant dumping 10.3 MB and hashing it on every edit -- 58 ms of the
    // edit path for a field nobody consults. It is kept, empty, so that a stored session from
    // either side still reads; an operator that ever needs it should take the graph's digests
    // from the publish, which computes them anyway.
    Json operation = {{"op_id", op_id}, {"intent", intent}, {"revision", draft->revision + 1},
        {"effect", effect}, {"issues", issues}, {"inverse", {{"restore_hash", ""}}},
        {"composite", ""}};
    draft->ops.push_back(operation);
    // Only the operation is recorded. Undo and redo rebuild the graph by replaying, so the
    // per-edit copy of the whole graph (49 ms on a real design) is not needed.
    draft->history.push_back({operation, nullptr, nullptr});
    draft->graph_snapshot.reset();
    draft->redo = Json::array(); draft->redo_history.clear();
    ++draft->revision; ++draft->op_seq;
    RefreshIssues(draft, issues);
    return true;
}

bool ApplyComposite(DraftModel* draft, const Json& intents, std::string* error) {
    if (!draft || !intents.is_array() || intents.empty()) {
        if (error) *error = "a composite edit needs a non-empty intents array";
        return false;
    }
    const std::uint64_t base_revision = draft->revision;
    const std::string base_version = draft->base_graph.value("version", "");
    const std::string composite_id = StableObjectId("composite", {base_version, std::to_string(draft->op_seq)});
    struct Pending { Json intent, effect, issues; };
    std::vector<Pending> pending;
    pending.reserve(intents.size());
    for (const auto& source_intent : intents) {
        if (!source_intent.is_object()) { if (error) *error = "every composite step must be an object"; return false; }
        Json intent = source_intent;
        const auto step_revision = intent.value("base_revision", -1);
        if (step_revision >= 0 && static_cast<std::uint64_t>(step_revision) != base_revision) {
            if (error) *error = "stale draft revision in composite step";
            return false;
        }
        intent["base_revision"] = -1;
        const std::string kind = intent.value("kind", "");
        if (!EditableKinds().count(kind)) {
            if (error) *error = "operation is refused or not implemented in this support matrix: " + kind;
            return false;
        }
        // A composite step arrives in the same wire shapes a single intent does, so it is
        // normalised the same way: flat fields are moved into `args` and name references are
        // resolved against the graph as it stands after the previous steps. Without this a
        // composite could never be applied at all -- the operations read their arguments from
        // `args`, and a flat step has none.
        if (!NormalizeIntent(draft->graph, &intent, error)) {
            std::string replay_error;
            RewindDraft(draft, draft->history.size(), &replay_error);
            return false;
        }
        if (!CheckReferences(draft->graph, intent, error) ||
            !CheckExpected(draft->graph, intent, error)) {
            std::string replay_error;
            RewindDraft(draft, draft->history.size(), &replay_error);
            return false;
        }
        Json effect, issues;
        if (!ApplyOperation(draft->graph, intent, &effect, &issues, error)) {
            std::string replay_error;
            RewindDraft(draft, draft->history.size(), &replay_error);
            return false;
        }
        pending.push_back({std::move(intent), std::move(effect), std::move(issues)});
    }
    draft->redo = Json::array();
    draft->redo_history.clear();
    for (auto& step : pending) {
        const std::string kind = step.intent.value("kind", "");
        const auto sequence = draft->op_seq++;
        const std::string op_id = StableObjectId("op", {base_version, std::to_string(sequence), kind, composite_id});
        Json operation = {{"op_id", op_id}, {"intent", step.intent}, {"revision", base_revision + 1},
            {"effect", step.effect}, {"issues", step.issues},
            {"inverse", {{"restore_hash", ""}}},
            {"composite", composite_id}};
        draft->ops.push_back(operation);
        draft->history.push_back({std::move(operation), nullptr, nullptr});
    }
    draft->graph_snapshot.reset();
    draft->revision = base_revision + 1;
    RefreshIssues(draft, Json::array());
    return true;
}

bool RewindDraft(DraftModel* draft, std::size_t op_count, std::string* error) {
    if (!draft) {
        if (error) *error = "no draft to rewind";
        return false;
    }
    // One copy of the frozen base, then the operations in order. Each operation is a pure
    // transform of the graph, so replaying the same prefix always produces the same document.
    draft->graph = draft->base_graph;
    const std::size_t count = std::min(op_count, draft->history.size());
    for (std::size_t index = 0; index < count; ++index) {
        const Json intent = draft->history[index].operation.value("intent", Json::object());
        Json effect, issues;
        std::string replay_error;
        if (!ApplyOperation(draft->graph, intent, &effect, &issues, &replay_error)) {
            if (error)
                *error = "cannot replay operation " + std::to_string(index) + ": " + replay_error;
            return false;
        }
    }
    draft->graph_snapshot.reset();
    return true;
}

bool UndoDraft(DraftModel* draft, std::string* error) {
    if (!draft || draft->history.empty()) { if (error) *error = "draft has no operation to undo"; return false; }
    const std::string composite = draft->history.back().operation.value("composite", "");
    do {
        auto record = std::move(draft->history.back()); draft->history.pop_back();
        if (!draft->ops.empty()) draft->ops.erase(draft->ops.end() - 1);
        // The record is shared; the draft needs its own mutable copy, and the record
        // itself becomes the current snapshot so the next operation reuses it.
        draft->redo_history.push_back(record); draft->redo.push_back(record.operation);
    } while (!composite.empty() && !draft->history.empty() &&
             draft->history.back().operation.value("composite", "") == composite);
    // The state to step back to is the one the remaining operations produce: replaying them
    // is cheaper than a copy of the graph after every edit, and it is exact by construction.
    if (!RewindDraft(draft, draft->history.size(), error)) return false;
    ++draft->revision; RefreshIssues(draft, Json::array()); return true;
}

bool RedoDraft(DraftModel* draft, std::string* error) {
    if (!draft) { if (error) *error = "draft has no operation to redo"; return false; }
    if (draft->redo_history.empty() && !draft->redo.empty()) {
        // A draft restored from the session store keeps the redo intents but not the
        // per-operation graph snapshots, so the intent is replayed instead.
        const Json entry = draft->redo.back();
        const Json intent = entry.value("intent", Json::object());
        Json remaining = draft->redo;
        remaining.erase(remaining.end() - 1);
        if (!ApplyIntent(draft, intent, error)) return false;
        draft->redo = remaining;
        return true;
    }
    if (draft->redo_history.empty()) { if (error) *error = "draft has no operation to redo"; return false; }
    const std::string composite = draft->redo_history.back().operation.value("composite", "");
    do {
        auto record = std::move(draft->redo_history.back()); draft->redo_history.pop_back();
        if (!draft->redo.empty()) draft->redo.erase(draft->redo.end() - 1);
        // The record is shared; the draft needs its own mutable copy, and the record
        // itself becomes the current snapshot so the next operation reuses it.
        draft->ops.push_back(record.operation); draft->history.push_back(std::move(record));
    } while (!composite.empty() && !draft->redo_history.empty() &&
             draft->redo_history.back().operation.value("composite", "") == composite);
    if (!RewindDraft(draft, draft->history.size(), error)) return false;
    ++draft->revision; RefreshIssues(draft, Json::array()); return true;
}

void DiscardDraft(DraftModel* draft) {
    if (!draft) return;
    draft->graph = draft->base_graph; draft->ops = Json::array(); draft->redo = Json::array();
    draft->graph_snapshot.reset();
    draft->history.clear(); draft->redo_history.clear(); ++draft->revision;
    RefreshIssues(draft, Json::array());
}

std::string DraftId(const DraftModel& draft) {
    Json payload = {{"schema", kDraftSchema}, {"base", draft.base_graph.value("version", "")}, {"ops", draft.ops}};
    return sigflow::sync::Sha256Hex(payload.dump()).substr(0, 32);
}

Json DraftState(const DraftModel& draft, bool include_graph) {
    Json blockers = Json::array();
    if (draft.ops.empty()) blockers.push_back("draft is empty");
    for (const auto& issue : draft.issues) if (issue.value("severity", "") == "blocking")
        blockers.push_back(issue.value("code", "issue") + ": " + issue.value("message", ""));
    const bool can_submit = blockers.empty();
    Json state = {{"schema", kDraftSchema}, {"base_version", draft.base_graph.value("version", "")},
        {"draft_id", DraftId(draft)}, {"revision", draft.revision}, {"op_seq", draft.op_seq},
        {"ops", draft.ops}, {"redo", draft.redo}, {"issues", draft.issues},
        {"can_submit", can_submit}, {"submit_blockers", blockers}};
    if (include_graph) {
        state["graph"] = draft.graph;
        state["graph_view"] = GraphView(draft.graph);
    }
    return state;
}

}  // namespace sigflow::graph_edit
