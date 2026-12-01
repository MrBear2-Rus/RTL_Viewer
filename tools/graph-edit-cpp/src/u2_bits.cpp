#include "graph_edit/u2_bits.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kBitSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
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

}  // namespace

int BitRange::Width() const { return std::abs(msb - lsb) + 1; }

int BitRange::BitAt(int index) const {
    // The k-th bit in declaration order: a descending range walks down from msb, an
    // ascending one walks up from msb.
    return ascending ? msb + index : msb - index;
}

Json RangeToJson(const BitRange& range) {
    return {{"net", range.net},
            {"msb", range.msb},
            {"lsb", range.lsb},
            {"width", range.Width()},
            {"ascending", range.ascending}};
}

Json MapBits(const BitRange& source, const BitRange& dest, const std::string& padding) {
    if (source.net.empty() || dest.net.empty()) {
        return Refusal("bits.missing_net", "both sides of a mapping need a net");
    }
    if (padding != "zero" && padding != "sign" && !padding.empty()) {
        return Refusal("bits.unknown_padding",
                       "padding must be 'zero', 'sign' or empty");
    }
    const int width = std::min(source.Width(), dest.Width());
    Json pairs = Json::array();
    for (int index = 0; index < width; ++index) {
        pairs.push_back({{"source", source.BitAt(index)},
                         {"dest", dest.BitAt(index)},
                         {"index", index}});
    }
    Json result = {{"schema", kBitSchema},
                   {"ok", true},
                   {"source", RangeToJson(source)},
                   {"dest", RangeToJson(dest)},
                   {"pairs", pairs},
                   {"counts", {{"mapped", width}}}};
    if (source.Width() > dest.Width()) {
        result["truncated"] = source.Width() - dest.Width();
        result["padding"] = "";
        result["note"] = "the source is wider than the destination: the low bits are "
                         "dropped";
    } else if (dest.Width() > source.Width()) {
        const int extended = dest.Width() - source.Width();
        result["truncated"] = 0;
        result["extended"] = extended;
        result["padding"] = padding.empty() ? "zero" : padding;
        // The padding bits are named explicitly, so nothing is padded silently.
        Json pad = Json::array();
        for (int index = 0; index < extended; ++index) {
            pad.push_back({{"dest", dest.BitAt(source.Width() + index)},
                           {"value", result["padding"] == "sign" ? "sign" : "0"}});
        }
        result["padding_bits"] = pad;
        result["note"] = "the destination is wider than the source: the high bits are "
                         "padding and are listed explicitly";
    } else {
        result["truncated"] = 0;
        result["extended"] = 0;
        result["padding"] = "";
    }
    return result;
}

Json Concatenate(const std::vector<BitRange>& parts) {
    if (parts.empty()) {
        return Refusal("bits.empty_concat", "a concatenation needs at least one part");
    }
    Json entries = Json::array();
    int total = 0;
    int position = 0;
    for (const auto& part : parts) {
        entries.push_back({{"net", part.net},
                           {"position", position},
                           {"width", part.Width()},
                           {"msb", part.msb},
                           {"lsb", part.lsb},
                           {"ascending", part.ascending}});
        position += part.Width();
        total += part.Width();
    }
    return {{"schema", kBitSchema},
            {"ok", true},
            {"order", "left-most is the most significant"},
            {"parts", entries},
            {"width", total}};
}

Json Repeat(const BitRange& range, int count) {
    if (count < 1) {
        return Refusal("bits.bad_repeat", "a repetition needs a positive count");
    }
    Json copies = Json::array();
    for (int index = 0; index < count; ++index) {
        copies.push_back({{"copy", index}, {"net", range.net},
                          {"width", range.Width()},
                          {"offset", index * range.Width()}});
    }
    return {{"schema", kBitSchema},
            {"ok", true},
            {"net", range.net},
            {"copies", copies},
            {"width", range.Width() * count},
            {"repeated", true}};
}

Json ConstantBit(const std::string& net, int bit, const std::string& value) {
    if (value != "0" && value != "1" && value != "x" && value != "z") {
        return Refusal("bits.bad_constant",
                       "a constant bit is '0', '1', 'x' or 'z'");
    }
    return {{"schema", kBitSchema},
            {"ok", true},
            {"net", net},
            {"bit", bit},
            {"value", value},
            {"constant", true}};
}

Json Aliases(const Json& graph, const std::string& definition) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("bits.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    // Two nets are aliases when the same connection set carries both names.
    Json aliases = Json::array();
    std::set<std::string> seen;
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::vector<std::string> nets = NetsOf(connection);
        if (nets.size() != 2) continue;
        const std::string primary = std::min(nets[0], nets[1]);
        const std::string secondary = std::max(nets[0], nets[1]);
        const std::string key = primary + "|" + secondary;
        if (!seen.insert(key).second) continue;
        aliases.push_back({{"a", NetName(graph, primary)},
                           {"b", NetName(graph, secondary)},
                           {"owner", connection.value("owner", "")},
                           {"pin", connection.value("pin", "")},
                           {"reason", "one connection carries both names"}});
    }
    return {{"schema", kBitSchema}, {"ok", true}, {"aliases", aliases},
            {"counts", {{"aliases", aliases.size()}}}};
}

Json Fanout(const Json& graph, const std::string& definition, const std::string& net) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("bits.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    std::string net_id = net;
    for (const auto& item : graph.value("nets", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("name", "") == net) net_id = item.value("id", "");
    }
    std::set<std::string> loaders;
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::vector<std::string> nets = NetsOf(connection);
        if (std::find(nets.begin(), nets.end(), net_id) == nets.end()) continue;
        if (connection.value("direction", "") != "input") continue;
        loaders.insert(connection.value("owner", "") + "." +
                       connection.value("pin", ""));
    }
    return {{"schema", kBitSchema}, {"ok", true}, {"net", net},
            {"loaders", static_cast<int>(loaders.size())},
            {"multi_fanout", loaders.size() > 1}};
}

Json ReplacementScope(const Json& graph, const std::string& definition,
                      const std::string& net, const std::string& mode,
                      const std::string& owner, const std::string& pin) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("bits.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");
    std::string net_id = net;
    for (const auto& item : graph.value("nets", Json::array())) {
        if (!item.is_object()) continue;
        if (item.value("name", "") == net) net_id = item.value("id", "");
    }
    Json sites = Json::array();
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        const std::vector<std::string> nets = NetsOf(connection);
        if (std::find(nets.begin(), nets.end(), net_id) == nets.end()) continue;
        const std::string connection_owner = connection.value("owner", "");
        const std::string connection_pin = connection.value("pin", "");
        if (mode == "single-branch") {
            // A single-branch replacement touches exactly one pin, and that pin must be
            // named: touching "the net" is precisely what this mode promises not to do.
            if (owner.empty() || pin.empty()) {
                return Refusal("bits.branch_not_named",
                               "a single-branch replacement must name the owner and pin "
                               "it replaces");
            }
            if (connection_owner != owner || connection_pin != pin) continue;
        } else if (mode != "whole-net") {
            return Refusal("bits.unknown_mode",
                           "the mode must be 'whole-net' or 'single-branch'");
        }
        sites.push_back({{"owner", connection_owner},
                         {"pin", connection_pin},
                         {"direction", connection.value("direction", "")}});
    }
    if (mode == "single-branch" && sites.empty()) {
        return Refusal("bits.no_such_branch",
                       "no connection carries that net at " + owner + "." + pin);
    }
    return {{"schema", kBitSchema},
            {"ok", true},
            {"net", net},
            {"mode", mode},
            {"sites", sites},
            {"counts", {{"sites", sites.size()}}},
            {"note", mode == "whole-net"
                         ? "every use-site of the net is replaced"
                         : "only the named pin is replaced; the other use-sites keep "
                           "their connection"}};
}

}  // namespace sigflow::graph_edit
