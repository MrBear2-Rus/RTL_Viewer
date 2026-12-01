#include "graph_edit/u2_registry.h"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

struct Entry {
    const char* type;
    const char* family;      // combinational | constant | mux | word | sequential | memory
    const char* role;        // what the entry is for, in one line
    std::vector<const char*> inputs;
    std::vector<const char*> outputs;
    bool editable;           // may an edit rewrite it as a generic cell
};

// The table is deliberately small and explicit: a cell that is not here is treated as
// opaque (techmapped), which is the safe direction.
const std::vector<Entry>& Table() {
    static const std::vector<Entry> table = {
        // --- gates: the base semantics every flow starts from ----------------------
        {"$not", "combinational", "bitwise NOT", {"A"}, {"Y"}, true},
        {"$and", "combinational", "bitwise AND", {"A", "B"}, {"Y"}, true},
        {"$or", "combinational", "bitwise OR", {"A", "B"}, {"Y"}, true},
        {"$xor", "combinational", "bitwise XOR", {"A", "B"}, {"Y"}, true},
        {"$xnor", "combinational", "bitwise XNOR", {"A", "B"}, {"Y"}, true},
        {"$reduce_and", "combinational", "AND reduction", {"A"}, {"Y"}, true},
        {"$reduce_or", "combinational", "OR reduction", {"A"}, {"Y"}, true},
        {"$reduce_xor", "combinational", "XOR reduction", {"A"}, {"Y"}, true},
        {"$logic_not", "combinational", "logical NOT", {"A"}, {"Y"}, true},
        {"$logic_and", "combinational", "logical AND", {"A", "B"}, {"Y"}, true},
        {"$logic_or", "combinational", "logical OR", {"A", "B"}, {"Y"}, true},
        // --- selections and wiring ------------------------------------------------
        {"$mux", "mux", "two-way select", {"A", "B", "S"}, {"Y"}, true},
        {"$pmux", "mux", "priority select", {"A", "B", "S"}, {"Y"}, true},
        {"$slice", "word", "bit slice", {"A"}, {"Y"}, true},
        {"$concat", "word", "bit concatenation", {"A", "B"}, {"Y"}, true},
        {"$shift", "word", "shift by a constant", {"A", "B"}, {"Y"}, true},
        {"$shiftx", "word", "shift with x fill", {"A", "B"}, {"Y"}, true},
        // --- word-level arithmetic and comparison ---------------------------------
        {"$add", "word", "addition", {"A", "B"}, {"Y"}, true},
        {"$sub", "word", "subtraction", {"A", "B"}, {"Y"}, true},
        {"$mul", "word", "multiplication", {"A", "B"}, {"Y"}, true},
        {"$div", "word", "division", {"A", "B"}, {"Y"}, true},
        {"$mod", "word", "modulo", {"A", "B"}, {"Y"}, true},
        {"$eq", "word", "equality", {"A", "B"}, {"Y"}, true},
        {"$ne", "word", "inequality", {"A", "B"}, {"Y"}, true},
        {"$lt", "word", "less than", {"A", "B"}, {"Y"}, true},
        {"$le", "word", "less or equal", {"A", "B"}, {"Y"}, true},
        {"$gt", "word", "greater than", {"A", "B"}, {"Y"}, true},
        {"$ge", "word", "greater or equal", {"A", "B"}, {"Y"}, true},
        // --- sequential -----------------------------------------------------------
        {"$dff", "sequential", "edge-triggered register", {"D", "CLK"}, {"Q"}, true},
        {"$dffe", "sequential", "register with enable", {"D", "EN", "CLK"}, {"Q"}, true},
        {"$adff", "sequential", "register with async reset", {"D", "ARST", "CLK"}, {"Q"},
         true},
        {"$adffe", "sequential", "register with async reset and enable",
         {"D", "EN", "ARST", "CLK"}, {"Q"}, true},
        {"$sdff", "sequential", "register with sync reset", {"D", "SRST", "CLK"}, {"Q"},
         true},
        {"$dlatch", "sequential", "level-sensitive latch", {"D", "EN"}, {"Q"}, true},
        {"$sr", "sequential", "set/reset latch", {"S", "R"}, {"Q"}, true},
        // --- memory --------------------------------------------------------------
        {"$mem", "memory", "memory object", {"RD_CLK", "WR_CLK"}, {"RD_DATA"}, false},
        {"$memrd", "memory", "memory read port", {"CLK", "ADDR"}, {"DATA"}, false},
        {"$memwr", "memory", "memory write port", {"CLK", "ADDR", "DATA"}, {}, false},
        {"$meminit", "memory", "memory initial content", {}, {}, false},
        // --- techmapped placeholders ---------------------------------------------
        {"$_AND_", "mapped", "gate-level AND", {"A", "B"}, {"Y"}, false},
        {"$_OR_", "mapped", "gate-level OR", {"A", "B"}, {"Y"}, false},
        {"$_NOT_", "mapped", "gate-level NOT", {"A"}, {"Y"}, false},
        {"$_DFF_P_", "mapped", "gate-level flip-flop", {"D", "C"}, {"Q"}, false},
    };
    return table;
}

Json ToJson(const Entry& entry) {
    Json inputs = Json::array();
    for (const char* pin : entry.inputs) inputs.push_back(pin);
    Json outputs = Json::array();
    for (const char* pin : entry.outputs) outputs.push_back(pin);
    return {{"type", entry.type},
            {"family", entry.family},
            {"role", entry.role},
            {"inputs", inputs},
            {"outputs", outputs},
            {"editable", entry.editable},
            {"opaque", !entry.editable}};
}

const Entry* Find(const std::string& type) {
    for (const auto& entry : Table()) {
        if (type == entry.type) return &entry;
    }
    return nullptr;
}

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kRegistrySchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
}

}  // namespace

std::string LockedYosysVersion() { return "0.49"; }

Json CellRegistry() {
    Json entries = Json::array();
    std::map<std::string, int> families;
    int editable = 0;
    for (const auto& entry : Table()) {
        entries.push_back(ToJson(entry));
        families[entry.family] += 1;
        if (entry.editable) ++editable;
    }
    Json family_counts = Json::object();
    for (const auto& item : families) family_counts[item.first] = item.second;
    return {{"schema", kRegistrySchema},
            {"yosys_version", LockedYosysVersion()},
            {"locked", true},
            {"entries", entries},
            {"families", family_counts},
            {"counts", {{"entries", Table().size()},
                        {"editable", editable},
                        {"opaque", static_cast<int>(Table().size()) - editable}}},
            {"note", "a cell that is not in this table is treated as opaque; this "
                     "registry never invents pins for an unknown type"}};
}

Json LookupCell(const std::string& cellType) {
    const Entry* entry = Find(cellType);
    if (entry == nullptr) {
        return {{"schema", kRegistrySchema},
                {"ok", true},
                {"type", cellType},
                {"family", "mapped"},
                {"role", "unknown type: treated as an opaque techmapped cell"},
                {"inputs", Json::array()},
                {"outputs", Json::array()},
                {"editable", false},
                {"opaque", true},
                {"known", false},
                {"note", "no semantics are assumed for an unknown cell type"}};
    }
    Json result = ToJson(*entry);
    result["schema"] = kRegistrySchema;
    result["ok"] = true;
    result["known"] = true;
    return result;
}

Json CheckCellSemantics(const Json& cell) {
    if (!cell.is_object()) {
        return Refusal("registry.invalid_cell", "the cell must be an object");
    }
    const std::string type = cell.value("cell_type", "");
    const Entry* entry = Find(type);
    if (entry == nullptr) {
        // Not a failure: an unknown type is mapped, and mapped cells are opaque.  What
        // would be wrong is pretending its pins are known.
        return {{"schema", kRegistrySchema},
                {"ok", true},
                {"type", type},
                {"known", false},
                {"opaque", true},
                {"editable", false},
                {"advice", "this cell is techmapped; edit around it, not inside it"}};
    }
    if (!entry->editable) {
        return Refusal("registry.mapped_is_opaque",
                       type + " is a mapped cell: its internals are not the generic "
                               "semantics, so an in-place edit would be a fiction",
                       {{"type", type}, {"family", entry->family}});
    }
    // A known editable cell must carry the pins the semantics declare.
    std::set<std::string> declared;
    for (const char* pin : entry->inputs) declared.insert(pin);
    for (const char* pin : entry->outputs) declared.insert(pin);
    std::set<std::string> present;
    for (const auto& connection : cell.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        present.insert(connection.value("pin", ""));
    }
    // `connections` is optional in a cell document; when it is absent, the check is a
    // statement about the registry, not about the cell.
    if (present.empty()) {
        return {{"schema", kRegistrySchema},
                {"ok", true},
                {"type", type},
                {"known", true},
                {"editable", true},
                {"family", entry->family},
                {"inputs", ToJson(*entry)["inputs"]},
                {"outputs", ToJson(*entry)["outputs"]},
                {"note", "the cell document lists no connections; the registry states the "
                         "semantics without checking an instance"}};
    }
    Json missing = Json::array();
    Json extra = Json::array();
    for (const auto& pin : declared) {
        if (!present.count(pin)) missing.push_back(pin);
    }
    for (const auto& pin : present) {
        if (!declared.count(pin)) extra.push_back(pin);
    }
    if (!missing.empty()) {
        return Refusal("registry.pin_mismatch",
                       type + " is missing declared pin(s): " + missing.dump(),
                       {{"type", type}, {"missing", missing}, {"extra", extra}});
    }
    return {{"schema", kRegistrySchema},
            {"ok", true},
            {"type", type},
            {"known", true},
            {"editable", true},
            {"family", entry->family},
            {"missing", Json::array()},
            {"extra", extra},
            {"note", extra.empty()
                         ? "the cell matches the declared semantics"
                         : "the cell has pins the registry does not declare; they are "
                           "reported, not invented"}};
}

}  // namespace sigflow::graph_edit
