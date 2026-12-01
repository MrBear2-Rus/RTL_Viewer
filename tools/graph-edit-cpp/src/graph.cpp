#include "graph_edit/graph.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <regex>
#include <set>
#include <unordered_map>

#include "graph_edit/identity.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

std::string PairKey(const std::string& module, const std::string& kind,
                    const std::string& name) {
    return module + "|" + kind + "|" + name;
}

std::string StringValue(const Json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_boolean()) return value.get<bool>() ? "1" : "0";
    return value.dump();
}

std::string ParamValue(std::string text) {
    static const std::regex encoded(R"(^s?(\d+)'([bodh])?([0-9a-fA-F_xz]+)$)");
    std::smatch match;
    if (!std::regex_match(text, match, encoded)) {
        if (!text.empty() && text.front() == '"' && text.back() == '"')
            return text.substr(1, text.size() - 2);
        return text;
    }
    const int base = match[2].str() == "h" ? 16 : match[2].str() == "o" ? 8 :
                     match[2].str() == "d" ? 10 : 2;
    std::string digits = match[3].str();
    digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
    for (auto& ch : digits) if (ch == 'x' || ch == 'z' || ch == 'X' || ch == 'Z') ch = '0';
    try {
        std::uint64_t number = std::stoull(digits, nullptr, base);
        const bool is_signed = !text.empty() && text.front() == 's';
        const auto width = static_cast<unsigned>(std::stoul(match[1].str()));
        if (is_signed && width > 0 && width < 64 && (number & (std::uint64_t{1} << (width - 1))))
            return std::to_string(static_cast<std::int64_t>(number - (std::uint64_t{1} << width)));
        return std::to_string(number);
    } catch (...) { return text; }
}

std::string ParamodBase(const std::string& type) {
    if (type.rfind("$paramod", 0) != 0) return {};
    size_t start = type.find('\\');
    if (start == std::string::npos) return {};
    ++start;
    size_t end = type.find('\\', start);
    if (end == std::string::npos) end = type.size();
    return type.substr(start, end - start);
}

std::string AttrSrc(const Json& object) {
    const auto attrs = object.value("attributes", Json::object());
    return attrs.value("src", std::string{});
}

// Yosys derives generated names (and `src` attributes) from the file name it is
// given. The Python oracle runs Yosys inside a sandbox with project-relative
// names, while this engine reads the frozen contents in memory with the absolute
// path, so `$and$fanout.v:7$1` and `$and$D:/.../fanout.v:7$1` are the same cell
// spelled differently. Folding the root prefix back to the declared relative
// path makes object ids, layout edge ids and provenance identical across both
// engines instead of only semantically equivalent.
std::string RelativizeSourcePaths(std::string text, const ProjectSnapshot& snapshot) {
    auto fold = [&](const std::vector<FrozenFile>& files) {
        for (const auto& file : files) {
            const std::string absolute =
                (fs::path(snapshot.root) / file.path).lexically_normal().generic_string();
            size_t at = 0;
            while ((at = text.find(absolute, at)) != std::string::npos) {
                text.replace(at, absolute.size(), file.path);
                at += file.path.size();
            }
        }
    };
    fold(snapshot.files);
    fold(snapshot.includes);
    return text;
}

std::string RelativeFile(const ProjectSnapshot& snapshot, const std::string& mapped_path) {
    for (const auto& file : snapshot.files) {
        const auto full = (fs::path(snapshot.root) / file.path).lexically_normal();
        if (sigflow::sync::SamePath(full.generic_string(), mapped_path)) return file.path;
        const auto mapped = fs::path(mapped_path).generic_string();
        if (mapped.size() >= file.path.size() &&
            mapped.compare(mapped.size() - file.path.size(), file.path.size(), file.path) == 0)
            return file.path;
    }
    return mapped_path;
}

Json UnknownOrigin(const std::string& note) {
    return {{"file", ""}, {"start", 0}, {"end", 0}, {"line", 0},
            {"col", 0}, {"kind", "unknown"}, {"note", note}};
}

Json OriginForEntry(const sigflow::sync::SourceMap& map, const ProjectSnapshot& snapshot,
                    const sigflow::sync::Entry* entry, const std::string& kind) {
    if (!entry) return UnknownOrigin("no source span");
    const auto* source = map.sources().Find(entry->file);
    std::uint32_t line = 1, column = 1;
    if (source) {
        for (std::uint32_t i = 0; i < entry->span.start && i < source->bytes.size(); ++i) {
            if (source->bytes[i] == '\n') { ++line; column = 1; }
            else ++column;
        }
    }
    std::string note;
    if (entry->coarse) note = "source span covers an enclosing procedural block";
    if (entry->ambiguous) {
        if (!note.empty()) note += "; ";
        note += "several Yosys source spans";
    }
    return {{"file", RelativeFile(snapshot, entry->file)},
            {"start", entry->span.start}, {"end", entry->span.end},
            {"line", line}, {"col", column}, {"kind", kind},
            {"coarse", entry->coarse}, {"ambiguous", entry->ambiguous},
            {"note", note}};
}

Json OriginFor(const sigflow::sync::SourceMap& map, const ProjectSnapshot& snapshot,
               const std::string& key, const std::string& kind,
               const std::string& note_if_missing) {
    const auto spans = map.SpansOf(key);
    if (spans.empty()) return UnknownOrigin(note_if_missing);
    Json origin = OriginForEntry(map, snapshot, spans.front(), kind);
    // Retain all candidates: the first display location is not proof that the
    // source is unique or that an enclosing span is an exact edit target.
    origin["candidates"] = Json::array();
    for (const auto* entry : spans)
        origin["candidates"].push_back(OriginForEntry(map, snapshot, entry, kind));
    origin["ambiguous"] = spans.size() > 1 || origin.value("ambiguous", false);
    origin["candidate_count"] = spans.size();
    return origin;
}

Json Relation(const std::string& id, const std::string& object,
              const std::string& relation, const Json& origin,
              const std::string& evidence, const std::string& graph_version,
              bool complete = false) {
    return {{"id", id}, {"obj", object}, {"rel", relation}, {"origin", origin},
            {"evidence", evidence}, {"pass", "write_json"},
            {"config", graph_version}, {"complete", complete}, {"note", ""},
            {"grade", origin.value("kind", "unknown") == "unknown" ? "unknown" : "located"},
            {"precise", false}};
}

int BitId(const Json& value) {
    if (value.is_number_integer()) return value.get<int>();
    const std::string constant = value.is_string() ? value.get<std::string>() : std::string{};
    if (constant == "0") return -1;
    if (constant == "1") return -2;
    if (constant == "x") return -3;
    if (constant == "z") return -4;
    throw std::runtime_error("unsupported Yosys connection bit: " + value.dump());
}

Json DeclaredRange(const Json& entry, std::size_t width) {
    if (width == 0) return {{"known", false}};
    const auto offset = entry.value("offset", std::int64_t{0});
    const bool ascending = entry.value("upto", 0) != 0;
    const auto upper = offset + static_cast<std::int64_t>(width) - 1;
    return {{"known", true}, {"left", ascending ? offset : upper},
            {"right", ascending ? upper : offset}, {"offset", offset},
            {"ascending", ascending}, {"width", width}};
}

std::string BitKey(const std::vector<int>& bits) {
    std::string result;
    for (const auto bit : bits) {
        if (!result.empty()) result.push_back(',');
        result += std::to_string(bit);
    }
    return result;
}

std::string Direction(const Json& value, const std::string& fallback = "input") {
    const auto direction = value.value("direction", fallback);
    if (direction == "input" || direction == "output" || direction == "inout") return direction;
    return "unknown";
}

Json AttributeStrings(const Json& attrs) {
    Json result = Json::object();
    if (!attrs.is_object()) return result;
    for (const auto& [key, value] : attrs.items()) result[key] = StringValue(value);
    return result;
}

std::string SourceGrade(const Json& relations, const std::string& object_id) {
    for (const auto& rel : relations) if (rel.value("obj", "") == object_id && rel.value("precise", false))
        return "declared";
    for (const auto& rel : relations) if (rel.value("obj", "") == object_id &&
        rel.value("origin", Json::object()).value("kind", "unknown") != "unknown") return "located";
    return "unknown";
}

}  // namespace

// nlohmann::json stores objects in a sorted map, so the port/cell declaration
// order of the netlist would be lost. The layout projection places pins in
// declaration order (`sg_layout._pins_of`), so the order is read once with an
// order-preserving parse.
struct DeclarationOrder {
    std::map<std::string, std::vector<std::string>> ports;
    std::map<std::string, std::map<std::string, std::vector<std::string>>> cell_pins;
};

DeclarationOrder ReadDeclarationOrder(const std::string& netlist_json) {
    DeclarationOrder order;
    try {
        const auto design = nlohmann::ordered_json::parse(netlist_json);
        const auto modules = design.find("modules");
        if (modules == design.end() || !modules->is_object()) return order;
        for (auto module = modules->begin(); module != modules->end(); ++module) {
            const std::string name = module.key();
            const auto ports = module->find("ports");
            if (ports != module->end() && ports->is_object())
                for (auto port = ports->begin(); port != ports->end(); ++port)
                    order.ports[name].push_back(port.key());
            const auto cells = module->find("cells");
            if (cells == module->end() || !cells->is_object()) continue;
            auto& pins = order.cell_pins[name];
            for (auto cell = cells->begin(); cell != cells->end(); ++cell) {
                const auto layout = cell->find("connections");
                if (layout == cell->end() || !layout->is_object()) continue;
                for (auto pin = layout->begin(); pin != layout->end(); ++pin)
                    pins[cell.key()].push_back(pin.key());
            }
        }
    } catch (const std::exception&) {
        // Ordering is a rendering nicety: a failed order parse must not fail the
        // graph, which falls back to the sorted key order.
    }
    return order;
}

bool BuildGraph(const ProjectSnapshot& snapshot, const std::string& netlist_json,
                Json* graph, std::string* error) {
    // Stage tracking: a thrown JSON/filesystem error must name where it happened
    // instead of surfacing as an anonymous type_error.
    std::string stage = "parse-netlist";
    try {
        const Json design = Json::parse(netlist_json);
        const Json modules = design.value("modules", Json::object());
        if (!modules.is_object() || modules.empty()) throw std::runtime_error("netlist contains no modules");
        if (!modules.contains(snapshot.top)) throw std::runtime_error("top module is missing from netlist: " + snapshot.top);

        stage = "source-map";
        sigflow::sync::SourceSet source_set;
        for (const auto& file : snapshot.files) {
            std::vector<std::uint8_t> bytes(file.contents.begin(), file.contents.end());
            source_set.Add(sigflow::sync::Snapshot::FromBytes(
                (fs::path(snapshot.root) / file.path).generic_string(), std::move(bytes)));
        }
        for (const auto& file : snapshot.includes) {
            std::vector<std::uint8_t> bytes(file.contents.begin(), file.contents.end());
            source_set.Add(sigflow::sync::Snapshot::FromBytes(
                (fs::path(snapshot.root) / file.path).generic_string(), std::move(bytes)));
        }
        sigflow::sync::BuildOptions options;
        options.stage = "rtl";
        // The embedded frontend strips UTF-8 BOM bytes for parsing while the
        // frozen source snapshot retains them. SourceMap now offsets first-line
        // spans back into the original byte buffer.
        options.strip_bom = true;
        options.producer = "sigflow-cpp-graph-edit";
        options.top = snapshot.top;
        for (size_t i = 0; i < snapshot.passes.size(); ++i) {
            if (i) options.passes += "; ";
            options.passes += snapshot.passes[i];
        }
        std::string map_error;
        // `design` was parsed above; hand it over instead of parsing the same bytes
    // a second time.
    const auto source_map =
        sigflow::sync::SourceMap::Build(design, netlist_json, source_set, options, &map_error);
        if (!map_error.empty()) throw std::runtime_error("source map build failed: " + map_error);

        stage = "graph-version";
        const auto declaration_order = ReadDeclarationOrder(netlist_json);
        const std::string digest = sigflow::sync::Sha256Hex(netlist_json);
        const std::string version_payload = Json({{"snapshot", snapshot.id}, {"netlist", digest},
                                                   {"synth", snapshot.synth_id},
                                                   {"schema", "sigflow.sgraph/1"}}).dump();
        const std::string graph_version = sigflow::sync::Sha256Hex(version_payload);
        Json out = {{"schema", "sigflow.sgraph/1"}, {"version", graph_version},
                    {"snapshot", snapshot.id}, {"top", ""}, {"netlist_digest", digest},
                    {"synth", {{"id", snapshot.synth_id}, {"passes", options.passes},
                               {"netlist_digest", digest}}},
                    {"defs", Json::array()}, {"ports", Json::array()},
                    {"instances", Json::array()}, {"cells", Json::array()},
                    {"nets", Json::array()}, {"connections", Json::array()},
                    {"usesites", Json::array()}, {"exprs", Json::array()},
                    {"processes", Json::array()}, {"relations", Json::array()},
                    {"issues", Json::array()}};
        stage = "definitions";
        std::set<std::string> module_names;
        for (const auto& [name, module] : modules.items()) { (void)module; module_names.insert(name); }
        std::map<std::string, std::string> def_id_by_name;
        for (const auto& [module_name, module] : modules.items()) {
            const std::string def_id = StableObjectId("def", {module_name});
            def_id_by_name[module_name] = def_id;
            const Json module_attributes = module.value("attributes", Json::object());
            Json attrs = Json::object();
            for (const auto& [key, value] : module_attributes.items())
                // `src` attributes carry the engine spelling of the file path too.
                attrs[key] = value.is_string()
                    ? Json(RelativizeSourcePaths(value.get<std::string>(), snapshot)) : value;
            const Json origin = OriginFor(source_map, snapshot,
                PairKey(module_name, "module", module_name), "located", "no module source span");
            std::string base_name = ParamodBase(module_name);
            const bool blackbox = attrs.contains("blackbox") && StringValue(attrs.at("blackbox")) != "0";
            const std::string kind = !base_name.empty() ? "specialization" : blackbox ? "blackbox" : "def";
            out["defs"].push_back({{"id", def_id}, {"name", module_name},
                {"file", origin.value("kind", "unknown") == "unknown" ? "" : origin.value("file", "")},
                {"origin", origin}, {"ports", Json::array()}, {"instances", Json::array()},
                {"cells", Json::array()}, {"attrs", AttributeStrings(attrs)},
                {"kind", kind}, {"base_name", base_name}});
            out["relations"].push_back(Relation(StableObjectId("rel", {"def", module_name}),
                def_id, "source", origin, "yosys-src", graph_version));
        }

        for (const auto& [module_name, module] : modules.items()) {
            const std::string def_id = def_id_by_name.at(module_name);
            std::map<int, std::string> bit_to_net;
            auto ensure_bit = [&](int bit) {
                auto found = bit_to_net.find(bit);
                if (found != bit_to_net.end()) return found->second;
                const std::string name = bit <= -1 && bit >= -4
                    ? std::string("1'b") + std::string(1, "01xz"[-bit - 1])
                    : "$" + std::to_string(bit);
                const std::string net_id = StableObjectId("net", {module_name, name});
                out["nets"].push_back({{"id", net_id}, {"parent", def_id}, {"name", name},
                    {"width", 1}, {"bits", Json::array({bit})}, {"hide_name", true},
                    {"origin", {{"file", ""}, {"start", 0}, {"end", 0}, {"line", 0},
                                 {"col", 0}, {"kind", "synthetic"}, {"note", "synthetic bit"}}}});
                bit_to_net.emplace(bit, net_id);
                return net_id;
            };
            auto bits_of = [&](const Json& list) {
                std::vector<int> bits;
                if (list.is_array()) for (const auto& item : list) bits.push_back(BitId(item));
                return bits;
            };
            stage = "nets";
            const Json netnames = module.value("netnames", Json::object());
            std::vector<std::pair<std::string, Json>> sorted_netnames;
            sorted_netnames.reserve(netnames.size());
            for (auto item = netnames.begin(); item != netnames.end(); ++item)
                sorted_netnames.emplace_back(item.key(), item.value());
            for (const auto& [raw_net_name, entry] : sorted_netnames) {
                stage = "nets/" + raw_net_name;
                const auto bits = bits_of(entry.value("bits", Json::array()));
                if (bits.empty()) continue;
                // Yosys names auto-generated nets after the cell that drives them,
                // so the same path folding applies to net identity.
                const std::string net_name = RelativizeSourcePaths(raw_net_name, snapshot);
                const std::string net_id = StableObjectId("net", {module_name, net_name});
                Json bit_json = Json::array();
                for (const int bit : bits) { bit_json.push_back(bit); bit_to_net.emplace(bit, net_id); }
                Json origin = OriginFor(source_map, snapshot, PairKey(module_name, "wire", raw_net_name),
                                        "located", "no source span");
                out["nets"].push_back({{"id", net_id}, {"parent", def_id}, {"name", net_name},
                    {"width", bits.size()}, {"bits", bit_json},
                    {"declared_range", DeclaredRange(entry, bits.size())},
                    {"hide_name", entry.value("hide_name", 0) != 0}, {"origin", origin}});
            }
            // Every cell/port bit must have a net object even if Yosys omitted a netname.
            // `value()` returns a temporary; `.items()` keeps a pointer to it, so the
            // document must be bound to a named variable instead of iterated inline.
            const Json module_cells = module.value("cells", Json::object());
            for (const auto& [cell_name, cell] : module_cells.items()) {
                (void)cell_name;
                const Json cell_connections = cell.value("connections", Json::object());
                for (const auto& [pin, raw_bits] : cell_connections.items()) {
                    (void)pin;
                    for (const int bit : bits_of(raw_bits)) if (!bit_to_net.count(bit)) ensure_bit(bit);
                }
            }
            stage = "ports";
            const auto port_entries = module.value("ports", Json::object());
            for (const auto& [port_name, entry] : port_entries.items())
                for (const int bit : bits_of(entry.value("bits", Json::array())))
                    if (!bit_to_net.count(bit)) ensure_bit(bit);

            // A `$paramod` definition is elaborated from a parameter set, not
            // declared in the source: its ports must stay grade `unknown` rather
            // than inheriting the declaration of the base module.
            const bool specialised = !ParamodBase(module_name).empty();
            Json port_ids = Json::array();
            std::vector<std::string> port_order;
            if (const auto found = declaration_order.ports.find(module_name);
                found != declaration_order.ports.end()) {
                for (const auto& name : found->second)
                    if (port_entries.contains(name)) port_order.push_back(name);
            }
            for (const auto& [port_name, entry] : port_entries.items())
                if (std::find(port_order.begin(), port_order.end(), port_name) == port_order.end())
                    port_order.push_back(port_name);
            for (const auto& port_name : port_order) {
                const auto& entry = port_entries.at(port_name);
                const std::string port_id = StableObjectId("def", {module_name, "port", port_name});
                const auto bits = bits_of(entry.value("bits", Json::array()));
                const Json origin = specialised
                    ? UnknownOrigin("parameter specialisation has no declaration of its own")
                    : OriginFor(source_map, snapshot,
                                PairKey(module_name, "port", port_name), "located",
                                "port declaration not located");
                const std::string direction = Direction(entry);
                out["ports"].push_back({{"id", port_id}, {"name", port_name},
                    {"direction", direction}, {"width", std::max<size_t>(1, bits.size())},
                    {"declared_range", DeclaredRange(entry, bits.size())},
                    {"is_reg", false}, {"origin", origin}});
                port_ids.push_back(port_id);
                out["relations"].push_back(Relation(StableObjectId("rel", {"port", module_name, port_name}),
                    port_id, "source", origin, "yosys-src", graph_version));
                Json net_ids = Json::array(), bit_json = Json::array();
                for (const int bit : bits) { net_ids.push_back(bit_to_net.at(bit)); bit_json.push_back(bit); }
                const std::string conn_id = StableObjectId("def", {module_name, "conn", port_name + "@port"});
                out["connections"].push_back({{"id", conn_id}, {"parent", def_id},
                    {"owner", port_id}, {"pin", port_name}, {"direction", direction},
                    {"net_ids", net_ids}, {"bits", bit_json}, {"origin", origin},
                    {"declared_range", DeclaredRange(entry, bits.size())},
                    {"expr", ""}, {"bit_range", {{"msb", bits.empty() ? 0 : static_cast<int>(bits.size() - 1)},
                                                   {"lsb", 0}, {"width", std::max<size_t>(1, bits.size())},
                                                   {"direction", bits.size() == 1 ? "single" : "descending"}}}});
            }

            stage = "cells";
            Json instance_ids = Json::array(), cell_ids = Json::array();
            const auto cells = module.value("cells", Json::object());
            for (const auto& [cell_name, cell] : cells.items()) {
                const std::string cell_type = cell.value("type", std::string{});
                const bool is_instance = module_names.count(cell_type) > 0;
                // Source lookups keep the engine spelling; identity and display use
                // the project-relative spelling shared with the Python core.
                const std::string cell_display = RelativizeSourcePaths(cell_name, snapshot);
                const std::string object_id =
                    StableObjectId(is_instance ? "inst" : "cell", {module_name, cell_display});
                const std::string subject_kind = "cell";
                const auto src_entries = source_map.SpansOf(PairKey(module_name, subject_kind, cell_name));
                Json origins = Json::array();
                for (const auto* entry : src_entries) {
                    // A Yosys src attribute locates an optimized object but is not
                    // a complete RTL mapping; preserve that distinction in IR.
                    const auto source_origin = OriginForEntry(source_map, snapshot, entry, "located");
                    if (std::find(origins.begin(), origins.end(), source_origin) == origins.end())
                        origins.push_back(source_origin);
                    (void)entry;
                }
                if (origins.empty()) origins.push_back(UnknownOrigin("no source span"));
                const Json origin = origins.front();
                Json target_ports = Json::object();
                if (is_instance) target_ports = modules.value(cell_type, Json::object()).value("ports", Json::object());
                const auto directions = cell.value("port_directions", Json::object());
                const auto connections = cell.value("connections", Json::object());
                // Pin order follows the netlist declaration order, not the sorted
                // key order: the layout places pins in that order.
                std::vector<std::string> pin_order;
                if (is_instance) {
                    if (const auto found = declaration_order.ports.find(cell_type);
                        found != declaration_order.ports.end())
                        for (const auto& name : found->second)
                            if (target_ports.contains(name)) pin_order.push_back(name);
                }
                for (const auto& [pin_name, target] : target_ports.items()) {
                    (void)target;
                    if (std::find(pin_order.begin(), pin_order.end(), pin_name) == pin_order.end())
                        pin_order.push_back(pin_name);
                }
                if (const auto found = declaration_order.cell_pins.find(module_name);
                    found != declaration_order.cell_pins.end()) {
                    if (const auto pins_found = found->second.find(cell_display);
                        pins_found != found->second.end())
                        for (const auto& name : pins_found->second)
                            if (connections.contains(name) &&
                                std::find(pin_order.begin(), pin_order.end(), name) == pin_order.end())
                                pin_order.push_back(name);
                }
                for (const auto& [pin_name, direction_value] : directions.items()) {
                    (void)direction_value;
                    if (std::find(pin_order.begin(), pin_order.end(), pin_name) == pin_order.end())
                        pin_order.push_back(pin_name);
                }
                Json pins = Json::array();
                for (const auto& pin_name : pin_order) {
                    Json spec;
                    if (target_ports.contains(pin_name)) {
                        const auto& target = target_ports.at(pin_name);
                        const auto raw = connections.value(pin_name, Json::array());
                        const size_t width = raw.is_array() && !raw.empty() ? raw.size() :
                            target.value("bits", Json::array()).size();
                        spec = {{"pin", pin_name}, {"width", width},
                                {"direction", Direction(target)}};
                    } else {
                        spec = {{"pin", pin_name},
                                {"width", connections.value(pin_name, Json::array()).size()},
                                {"direction", StringValue(directions.value(pin_name, Json::object()))}};
                    }
                    pins.push_back(spec);
                }
                const std::string encoded_base = ParamodBase(cell_type);
                if (is_instance) {
                    Json params = Json::object();
                    if (encoded_base.empty()) {
                        const Json parameters = cell.value("parameters", Json::object());
                        for (const auto& [name, value] : parameters.items())
                            params[name[0] == '\\' ? name.substr(1) : name] = StringValue(value);
                    } else {
                        const size_t start = cell_type.find('\\');
                        if (start != std::string::npos) {
                            size_t cursor = cell_type.find('\\', start + 1);
                            while (cursor != std::string::npos) {
                                const size_t next = cell_type.find('\\', cursor + 1);
                                const std::string item = cell_type.substr(cursor + 1,
                                    (next == std::string::npos ? cell_type.size() : next) - cursor - 1);
                                const size_t equal = item.find('=');
                                if (equal != std::string::npos) params[item.substr(0, equal)] = ParamValue(item.substr(equal + 1));
                                cursor = next;
                            }
                        }
                    }
                    out["instances"].push_back({{"id", object_id}, {"name", cell_display},
                        {"parent", def_id}, {"module_ref", cell_type}, {"params", params},
                        {"origin", origin}, {"kind", encoded_base.empty() ? "instance" : "paramod"},
                        {"specialization", encoded_base}});
                    instance_ids.push_back(object_id);
                    out["relations"].push_back(Relation(StableObjectId("rel", {"instance", module_name, cell_display}),
                        object_id, "instance", origin, "yosys-src", graph_version));
                } else {
                    // Only the small parameters the analyses read are published
                    // (memory identity/width/clock-enable). A memory cell can carry
                    // its whole initial contents in a parameter, and copying that
                    // into the graph document is what made graph building run out of
                    // memory, so large values are dropped by name and by length.
                    nlohmann::json cell_params = nlohmann::json::object();
                    {
                        static const char* kKept[] = {"MEMID", "WIDTH", "ABITS",
                                                      "CLK_ENABLE", "CLK_POLARITY",
                                                      "TRANSPARENT", "PORTID"};
                        const auto params = cell.find("parameters");
                        if (params != cell.end() && params->is_object()) {
                            for (const char* wanted : kKept) {
                                const auto entry = params->find(wanted);
                                if (entry == params->end()) continue;
                                if (entry->is_string()) {
                                    const std::string value = entry->get<std::string>();
                                    if (value.size() <= 64) {
                                        std::string key = wanted;
                                        if (!key.empty() && key.front() == '\\')
                                            key.erase(0, 1);
                                        cell_params[key] = value;
                                    }
                                } else if (entry->is_number_integer()) {
                                    cell_params[wanted] = entry->dump();
                                }
                            }
                        }
                    }
                    out["cells"].push_back({{"id", object_id}, {"name", cell_display},
                        {"parent", def_id}, {"cell_type", cell_type}, {"origins", origins},
                        {"pins", pins}, {"params", cell_params},
                        {"source_ambiguous", origins.size() > 1},
                        {"source_unknown", origin.value("kind", "unknown") == "unknown"}});
                    cell_ids.push_back(object_id);
                    for (size_t i = 0; i < origins.size(); ++i)
                        out["relations"].push_back(Relation(StableObjectId("rel", {"cell", module_name, cell_display, std::to_string(i)}),
                            object_id, "cell", origins[i], origins[i].value("kind", "unknown") == "unknown" ? "unknown" : "yosys-src",
                            graph_version));
                }
                if (is_instance && !encoded_base.empty())
                    out["issues"].push_back({{"code", "PARAMOD_INSTANCE"},
                        {"message", "instance " + cell_display + " is a parameter specialisation"},
                        {"severity", "warning"}, {"obj", object_id}, {"group", ""}, {"fix", ""}});
                for (const auto& [pin_name, raw_bits] : connections.items()) {
                    const auto bits = bits_of(raw_bits);
                    Json declared = {{"known", false}};
                    if (is_instance && target_ports.contains(pin_name)) {
                        const auto& port = target_ports.at(pin_name);
                        const auto port_bits = port.value("bits", Json::array());
                        if (port_bits.is_array() && port_bits.size() == bits.size())
                            declared = DeclaredRange(port, port_bits.size());
                    }
                    Json net_ids = Json::array(), bit_json = Json::array();
                    for (const int bit : bits) { net_ids.push_back(bit_to_net.at(bit)); bit_json.push_back(bit); }
                    const std::string direction = directions.value(pin_name, std::string{});
                    const std::string conn_id = StableObjectId("def", {module_name, "conn", cell_display + "." + pin_name});
                    out["connections"].push_back({{"id", conn_id}, {"parent", def_id},
                        {"owner", object_id}, {"pin", pin_name}, {"direction", direction},
                        {"net_ids", net_ids}, {"bits", bit_json}, {"origin", origin},
                        {"declared_range", declared},
                        {"expr", ""}, {"bit_range", {{"msb", bits.empty() ? 0 : static_cast<int>(bits.size() - 1)},
                            {"lsb", 0}, {"width", bits.size()},
                            {"direction", bits.size() == 1 ? "single" : "descending"}}}});
                }
                if (is_instance) for (const auto& [pin_name, target] : target_ports.items()) {
                    if (connections.contains(pin_name)) continue;
                    const std::string conn_id = StableObjectId("def", {module_name, "conn", cell_display + "." + pin_name});
                    out["connections"].push_back({{"id", conn_id}, {"parent", def_id},
                        {"owner", object_id}, {"pin", pin_name}, {"direction", Direction(target)},
                        {"net_ids", Json::array()}, {"bits", Json::array()}, {"origin", origin},
                        {"declared_range", DeclaredRange(target, target.value("bits", Json::array()).size())},
                        {"expr", ""}, {"bit_range", {{"msb", 0}, {"lsb", 0}, {"width", 1}, {"direction", "single"}}}});
                }
            }
            for (auto& definition : out["defs"]) if (definition.at("id") == def_id) {
                definition["ports"] = port_ids;
                definition["instances"] = instance_ids;
                definition["cells"] = cell_ids;
            }
        }
        out["top"] = def_id_by_name.at(snapshot.top);
        stage = "usesites";
        // One use site per connection bit. The connection's identity fields and
        // its declared range do not change per bit, so they are read once here
        // instead of once per bit (a CPU design has tens of thousands of bits).
        for (const auto& conn : out["connections"]) {
            const auto& bits = conn.at("bits");
            const auto& nets = conn.at("net_ids");
            const std::string& connection_id = conn.at("id").get_ref<const std::string&>();
            const Json& parent = conn.at("parent");
            const Json& owner = conn.at("owner");
            const Json& pin = conn.at("pin");
            const Json& direction = conn.at("direction");
            const Json bit_range = {{"msb", bits.size() - 1}, {"lsb", 0},
                                    {"width", bits.size()},
                                    {"direction", bits.size() == 1 ? "single" : "descending"}};
            const auto range_field = conn.find("declared_range");
            const bool range_known = range_field != conn.end() && range_field->is_object() &&
                                     range_field->value("known", false) &&
                                     range_field->value("width", std::size_t{0}) == bits.size();
            const auto range_offset =
                range_known ? range_field->value("offset", std::int64_t{0}) : std::int64_t{0};
            const bool range_ascending =
                range_known && range_field->value("ascending", false);
            for (size_t i = 0; i < bits.size() && i < nets.size(); ++i) {
                Json site = {{"id", StableObjectId("use", {connection_id, std::to_string(i)})},
                    {"parent", parent}, {"net", nets[i]}, {"owner", owner},
                    {"connection", connection_id}, {"bit_index", i},
                    {"pin", pin}, {"bit", bits[i]},
                    {"direction", direction},
                    {"range", bit_range}};
                if (range_known) {
                    site["declared_index"] = range_offset + static_cast<std::int64_t>(
                        range_ascending ? bits.size() - 1 - i : i);
                }
                out["usesites"].push_back(std::move(site));
            }
        }
        for (const auto& cell : out["cells"]) {
            const std::string type = cell.at("cell_type");
            if (cell.value("source_ambiguous", false))
                out["issues"].push_back({{"code", "CELL_SOURCE_AMBIGUOUS"},
                    {"message", "cell " + cell.at("name").get<std::string>() + " maps to several source sites after optimization"},
                    {"severity", "warning"}, {"obj", cell.at("id")}, {"group", ""}, {"fix", ""}});
            if (type.rfind("$mem", 0) == 0)
                out["issues"].push_back({{"code", "MEMORY_CELL"}, {"message", "memory cell is display-only"},
                    {"severity", "warning"}, {"obj", cell.at("id")}, {"group", ""}, {"fix", ""}});
            if (type.rfind("$lut", 0) == 0 || type.rfind("$_", 0) == 0 || type.rfind("$__", 0) == 0)
                out["issues"].push_back({{"code", "TECH_CELL"}, {"message", "technology cell is display-only"},
                    {"severity", "warning"}, {"obj", cell.at("id")}, {"group", ""}, {"fix", ""}});
        }
        stage = "invariants";
        const Json invariant_issues = GraphIssues(out);
        for (const auto& issue : invariant_issues) out["issues"].push_back(issue);
        *graph = std::move(out);
        return true;
    } catch (const std::exception& exception) {
        if (error) *error = std::string("build-graph/") + stage + ": " + exception.what();
        return false;
    }
}

// ---------------------------------------------------------------------------
// Object tables, indexed once
//
// Both queries below used to copy whole tables out of the graph (`value()` by
// value) and then scan them once per candidate: `GraphIssues` searched the port
// table twice per connection and resolved an owner's name per driven bit, and
// `GraphView` copied the port/instance/cell/net tables and scanned every
// connection once per definition. On a 2,928 connection CPU graph that is tens
// of millions of comparisons and string copies; the index makes each of them a
// hash lookup.
// ---------------------------------------------------------------------------
namespace {

const Json& GraphArrayField(const Json& object, const char* key) {
    static const Json empty = Json::array();
    const auto found = object.find(key);
    if (found == object.end() || !found->is_array()) return empty;
    return *found;
}

const std::string& GraphStringField(const Json& object, const char* key) {
    static const std::string empty;
    const auto found = object.find(key);
    if (found == object.end() || !found->is_string()) return empty;
    return found->get_ref<const std::string&>();
}

const std::string& GraphStringValue(const Json& value) {
    static const std::string empty;
    return value.is_string() ? value.get_ref<const std::string&>() : empty;
}

const std::vector<const Json*> kNoConnections;

struct GraphTables {
    const Json& defs;
    const Json& ports;
    const Json& instances;
    const Json& cells;
    const Json& nets;
    const Json& connections;
    // First entry wins, matching the `find_if` scans these replace.
    std::unordered_map<std::string, const Json*> port_by_id;
    std::unordered_map<std::string, const Json*> instance_by_id;
    std::unordered_map<std::string, const Json*> cell_by_id;
    std::unordered_map<std::string, const Json*> def_by_id;
    std::unordered_map<std::string, const Json*> def_by_name;
    // `GraphView` assigned `map[id] = object`, so a duplicate resolves to the
    // last entry; the edge projection did the same for net names.
    std::unordered_map<std::string, const Json*> net_by_id;
    std::unordered_map<std::string, std::string> owner_name;  // ports, then instances, then cells
    std::unordered_map<std::string, std::vector<const Json*>> connections_by_parent;

    explicit GraphTables(const Json& graph)
        : defs(GraphArrayField(graph, "defs")),
          ports(GraphArrayField(graph, "ports")),
          instances(GraphArrayField(graph, "instances")),
          cells(GraphArrayField(graph, "cells")),
          nets(GraphArrayField(graph, "nets")),
          connections(GraphArrayField(graph, "connections")) {
        port_by_id.reserve(ports.size());
        for (const auto& port : ports) port_by_id.emplace(GraphStringField(port, "id"), &port);
        instance_by_id.reserve(instances.size());
        for (const auto& instance : instances)
            instance_by_id.emplace(GraphStringField(instance, "id"), &instance);
        cell_by_id.reserve(cells.size());
        for (const auto& cell : cells) cell_by_id.emplace(GraphStringField(cell, "id"), &cell);
        def_by_id.reserve(defs.size());
        for (const auto& definition : defs)
            def_by_id.emplace(GraphStringField(definition, "id"), &definition);
        def_by_name.reserve(defs.size());
        for (const auto& definition : defs)
            def_by_name.emplace(GraphStringField(definition, "name"), &definition);
        net_by_id.reserve(nets.size());
        for (const auto& net : nets) net_by_id[GraphStringField(net, "id")] = &net;
        // `GraphOwnerName` searched ports, then instances, then cells, and fell
        // back to the id itself when the entry carries no name.
        owner_name.reserve(ports.size() + instances.size() + cells.size());
        for (const auto* table : {&ports, &instances, &cells})
            for (const auto& item : *table) {
                const std::string& id = GraphStringField(item, "id");
                const auto named = item.find("name");
                owner_name.emplace(id, named != item.end() && named->is_string()
                                           ? named->get_ref<const std::string&>()
                                           : id);
            }
        connections_by_parent.reserve(defs.size() * 2 + 1);
        for (const auto& connection : connections)
            connections_by_parent[GraphStringField(connection, "parent")].push_back(&connection);
    }

    const std::string& OwnerName(const std::string& id) const {
        const auto found = owner_name.find(id);
        return found == owner_name.end() ? id : found->second;
    }

    bool IsOwner(const std::string& id) const {
        return port_by_id.find(id) != port_by_id.end() ||
               instance_by_id.find(id) != instance_by_id.end() ||
               cell_by_id.find(id) != cell_by_id.end();
    }
};

template <typename Map>
const Json* GraphFind(const Map& map, const std::string& key) {
    const auto found = map.find(key);
    return found == map.end() ? nullptr : found->second;
}

// The driver map is keyed by (parent id, bit) instead of a std::string pair: a
// real design takes one entry per driven bit, and interning the parent id keeps
// that from copying the definition id tens of thousands of times.
std::uint64_t DriverKey(std::uint32_t parent, int bit) {
    return (static_cast<std::uint64_t>(parent) << 32) | static_cast<std::uint32_t>(bit);
}

std::uint32_t InternParent(std::unordered_map<std::string, std::uint32_t>* index,
                           const std::string& parent) {
    const auto found = index->find(parent);
    if (found != index->end()) return found->second;
    const auto next = static_cast<std::uint32_t>(index->size());
    index->emplace(parent, next);
    return next;
}

}  // namespace

Json GraphIssues(const Json& graph) {
    Json issues = Json::array();
    const GraphTables tables(graph);
    const Json& definitions = tables.defs;
    const Json& ports = tables.ports;
    const Json& instances = tables.instances;
    const Json& net_list = tables.nets;
    const Json& connections = tables.connections;
    std::map<std::string, std::string> owner_parent;
    for (const auto& instance : instances)
        owner_parent[GraphStringField(instance, "id")] = GraphStringField(instance, "parent");
    for (const auto& cell : tables.cells)
        owner_parent[GraphStringField(cell, "id")] = GraphStringField(cell, "parent");
    for (const auto& definition : definitions)
        for (const auto& port : GraphArrayField(definition, "ports"))
            owner_parent[GraphStringValue(port)] = GraphStringField(definition, "id");
    for (const auto& port : ports) {
        if (port.value("width", 1) <= 0)
            issues.push_back({{"code", "PORT_WIDTH"}, {"message", "port width must be positive"},
                {"severity", "blocking"}, {"obj", port.value("id", "")}, {"group", ""}, {"fix", ""}});
        const auto direction = GraphStringField(port, "direction");
        if (direction != "input" && direction != "output" && direction != "inout")
            issues.push_back({{"code", "PORT_DIRECTION"}, {"message", "port direction is invalid"},
                {"severity", "blocking"}, {"obj", port.value("id", "")}, {"group", ""}, {"fix", ""}});
    }
    std::unordered_map<std::uint64_t, std::vector<std::string>> drivers;
    drivers.reserve(connections.size() * 2);
    std::unordered_map<std::string, std::uint32_t> parent_index;
    for (const auto& conn : connections) {
        const std::string& owner = GraphStringField(conn, "owner");
        const std::string& direction = GraphStringField(conn, "direction");
        const Json* port = GraphFind(tables.port_by_id, owner);
        // In this model an *input* port pin is a source (the outside world drives
        // it) and every other pin with direction "output" drives its net. An
        // output port pin is a sink: it is driven inside the definition. Counting
        // output ports as drivers made every `assign out = internal;` alias look
        // like a multi-driver net.
        const bool driver = port != nullptr ? direction == "input" : direction == "output";
        if (direction != "input" && direction != "output" && direction != "inout")
            issues.push_back({{"code", "CONN_DIRECTION"}, {"message", "connection has an unknown direction"},
                {"severity", "blocking"}, {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
        const std::string& parent = GraphStringField(conn, "parent");
        const auto owner_scope = owner_parent.find(owner);
        if (owner_scope == owner_parent.end() || owner_scope->second != parent)
            issues.push_back({{"code", "CONN_SCOPE"}, {"message", "connection is outside its owner's definition"},
                {"severity", "blocking"}, {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
        if (port != nullptr && direction != GraphStringField(*port, "direction"))
            issues.push_back({{"code", "CONN_DIRECTION"}, {"message", "port boundary connection direction does not match its declaration"},
                {"severity", "blocking"}, {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
        const Json& bit_values = GraphArrayField(conn, "bits");
        const Json& net_values = GraphArrayField(conn, "net_ids");
        if (bit_values.size() != net_values.size())
            issues.push_back({{"code", "CONN_WIDTH"}, {"message", "connection bit and net arrays have different widths"},
                {"severity", "blocking"}, {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
        // Every bit of one connection shares its driver label and its parent.
        std::string driver_label;
        std::uint32_t parent_id = 0;
        bool have_parent_id = false;
        for (size_t index = 0; index < bit_values.size(); ++index) {
            const auto& bit = bit_values[index];
            if (driver && bit.is_number_integer()) {
                if (driver_label.empty())
                    driver_label = tables.OwnerName(owner) + "." + GraphStringField(conn, "pin");
                if (!have_parent_id) {
                    parent_id = InternParent(&parent_index, parent);
                    have_parent_id = true;
                }
                drivers[DriverKey(parent_id, bit.get<int>())].push_back(driver_label);
            }
            if (index < net_values.size()) {
                const std::string& net_id = GraphStringValue(net_values[index]);
                const Json* net = GraphFind(tables.net_by_id, net_id);
                bool found = false;
                if (net != nullptr && GraphStringField(*net, "parent") == parent) {
                    for (const auto& net_bit : GraphArrayField(*net, "bits"))
                        if (net_bit == bit) { found = true; break; }
                }
                if (!found) issues.push_back({{"code", "NET_MISSING"}, {"message", "connection references a missing or mismatched bit net"},
                    {"severity", "blocking"}, {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
            }
        }
        if (!tables.IsOwner(owner))
            issues.push_back({{"code", "CONN_ORPHAN"},
                {"message", "connection owner is missing"}, {"severity", "blocking"},
                {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
        if (tables.def_by_id.find(parent) == tables.def_by_id.end())
            issues.push_back({{"code", "CONN_SCOPE"},
                {"message", "connection parent definition is missing"}, {"severity", "blocking"},
                {"obj", conn.value("id", "")}, {"group", ""}, {"fix", ""}});
    }
    for (const auto& inst : instances) {
        const std::string& parent = GraphStringField(inst, "parent");
        if (tables.def_by_id.find(parent) == tables.def_by_id.end())
            issues.push_back({{"code", "INST_ORPHAN"},
                {"message", "instance parent definition is missing"}, {"severity", "blocking"},
                {"obj", inst.value("id", "")}, {"group", ""}, {"fix", ""}});
    }
    for (const auto& net : net_list)
        if (tables.def_by_id.find(GraphStringField(net, "parent")) == tables.def_by_id.end())
            issues.push_back({{"code", "NET_ORPHAN"}, {"message", "net parent definition is missing"},
                {"severity", "blocking"}, {"obj", net.value("id", "")}, {"group", ""}, {"fix", ""}});
    for (const auto& net : net_list) {
        const std::string& parent = GraphStringField(net, "parent");
        const auto parent_found = parent_index.find(parent);
        const bool have_parent_id = parent_found != parent_index.end();
        const std::uint32_t parent_id = have_parent_id ? parent_found->second : 0;
        std::set<std::string> involved;
        size_t multi_driver_bits = 0;
        for (const auto& bit : GraphArrayField(net, "bits")) {
            if (!have_parent_id || !bit.is_number_integer()) continue;
            const auto found = drivers.find(DriverKey(parent_id, bit.get<int>()));
            if (found != drivers.end() && found->second.size() > 1) {
                ++multi_driver_bits;
                involved.insert(found->second.begin(), found->second.end());
            }
        }
        if (multi_driver_bits) {
            std::string names;
            for (const auto& item : involved) { if (!names.empty()) names += ", "; names += item; }
            issues.push_back({{"code", "NET_MULTIDRIVER"},
                {"message", "net " + GraphStringField(net, "name") + " has " + std::to_string(multi_driver_bits) +
                    " bit(s) with more than one driver: " + names},
                {"severity", "blocking"}, {"obj", net.value("id", "")}, {"group", ""}, {"fix", ""}});
            continue;
        }
        const Json* definition = GraphFind(tables.def_by_id, parent);
        const bool blackbox = definition != nullptr && definition->value("kind", "") == "blackbox";
        if (!blackbox && !net.value("hide_name", false) && !GraphStringField(net, "name").empty()) {
            bool any_driver = false;
            for (const auto& bit : GraphArrayField(net, "bits")) {
                if (!have_parent_id || !bit.is_number_integer()) continue;
                const auto found = drivers.find(DriverKey(parent_id, bit.get<int>()));
                if (found != drivers.end() && !found->second.empty()) { any_driver = true; break; }
            }
            if (!any_driver) issues.push_back({{"code", "NET_UNDRIVEN"},
                {"message", "net " + GraphStringField(net, "name") + " has no driver"},
                {"severity", "warning"}, {"obj", net.value("id", "")}, {"group", ""}, {"fix", ""}});
        }
    }
    return issues;
}

Json GraphView(const Json& graph) {
    const GraphTables tables(graph);
    Json result = {{"schema", "sigflow.sgraph-view/1"},
                   {"graph_version", graph.value("version", "")},
                   {"snapshot", graph.value("snapshot", "")},
                   {"top", graph.value("top", "")}, {"defs", Json::array()},
                   {"issues", GraphIssues(graph)}};
    // The projection used `map[id] = object`, so a duplicated id resolves to the
    // last entry; keep pointers, not copies.
    std::unordered_map<std::string, const Json*> ports;
    ports.reserve(tables.ports.size());
    for (const auto& port : tables.ports) ports[GraphStringField(port, "id")] = &port;
    std::unordered_map<std::string, const Json*> instances;
    instances.reserve(tables.instances.size());
    for (const auto& instance : tables.instances)
        instances[GraphStringField(instance, "id")] = &instance;
    std::unordered_map<std::string, const Json*> cells;
    cells.reserve(tables.cells.size());
    for (const auto& cell : tables.cells) cells[GraphStringField(cell, "id")] = &cell;
    for (const auto& def : tables.defs) {
        Json nodes = Json::array(), edges = Json::array();
        const std::string& def_id = GraphStringField(def, "id");
        for (const auto& id : GraphArrayField(def, "ports")) {
            const Json& port = *ports.at(GraphStringValue(id));
            nodes.push_back({{"id", id}, {"kind", "port"}, {"name", port.value("name", "")},
                {"direction", port.value("direction", "input")}, {"width", port.value("width", 1)}, {"def", def_id},
                {"editable", false}, {"read_only_reason", "C++ source edit mapping is not implemented"}});
        }
        for (const auto& id : GraphArrayField(def, "instances")) {
            const Json& inst = *instances.at(GraphStringValue(id));
            Json pins = Json::array();
            const Json* target = GraphFind(tables.def_by_name, GraphStringField(inst, "module_ref"));
            if (target != nullptr)
                for (const auto& pid : GraphArrayField(*target, "ports")) {
                    const Json& port = *ports.at(GraphStringValue(pid));
                    pins.push_back({{"name", port.value("name", "")}, {"direction", port.value("direction", "input")},
                                    {"width", port.value("width", 1)}});
                }
            nodes.push_back({{"id", id}, {"kind", "instance"}, {"name", inst.value("name", "")},
                {"module", inst.value("module_ref", "")}, {"def", def_id}, {"params", inst.value("params", Json::object())},
                {"pins", pins}, {"has_def", target != nullptr},
                {"source_grade", "located"}, {"editable", false},
                {"read_only_reason", "RTL candidate generation is not implemented in C++"}});
        }
        for (const auto& id : GraphArrayField(def, "cells")) {
            const Json& cell = *cells.at(GraphStringValue(id));
            nodes.push_back({{"id", id}, {"kind", "cell"}, {"name", cell.value("name", "")},
                {"cell_type", cell.value("cell_type", "")}, {"def", def_id},
                {"pins", cell.value("pins", Json::array())},
                {"source_grade", cell.value("source_ambiguous", false) ? "ambiguous" :
                                 cell.value("source_unknown", true) ? "unknown" : "located"},
                {"editable", false}, {"read_only_reason", "C++ RTL write-back is not implemented"}});
        }
        // Connections belong to one definition, so they are grouped once instead
        // of scanning the whole connection array per definition.
        const auto grouped = tables.connections_by_parent.find(def_id);
        const auto& connections = grouped == tables.connections_by_parent.end() ? kNoConnections
                                                                               : grouped->second;
        for (const auto* conn : connections) {
            const Json& bits = GraphArrayField(*conn, "bits");
            const Json& net_ids = GraphArrayField(*conn, "net_ids");
            // Per-connection fields are read once, not once per bit.
            const std::string& connection_id = GraphStringField(*conn, "id");
            const std::string& pin = GraphStringField(*conn, "pin");
            const std::string& expr = GraphStringField(*conn, "expr");
            const std::string& owner = GraphStringField(*conn, "owner");
            const std::string& direction = GraphStringField(*conn, "direction");
            const auto range_field = conn->find("bit_range");
            const Json range = range_field == conn->end() ? Json::object() : *range_field;
            for (size_t index = 0; index < bits.size(); ++index) {
                const std::string net_id = index < net_ids.size() ? GraphStringValue(net_ids[index])
                                                                  : std::string{};
                const Json* net = GraphFind(tables.net_by_id, net_id);
                edges.push_back({{"id", connection_id + ":" + std::to_string(index)},
                    {"pin", pin}, {"expr", expr},
                    {"range", range},
                    {"owner", owner}, {"direction", direction},
                    {"net", net_id}, {"net_name", net == nullptr ? "" : net->value("name", "")},
                    {"bit", bits[index]}});
            }
        }
        result["defs"].push_back({{"def", def_id}, {"name", def.value("name", "")},
                                  {"nodes", nodes}, {"edges", edges}});
    }
    return result;
}

}  // namespace sigflow::graph_edit
