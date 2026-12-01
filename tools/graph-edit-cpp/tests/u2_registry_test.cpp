// U5.9: the built-in cell registry.  A known cell has declared pins; an unknown or
// techmapped cell is opaque, and the registry never invents pins for it.
#include <cstdio>
#include <string>

#include "graph_edit/u2_registry.h"

using sigflow::graph_edit::CellRegistry;
using sigflow::graph_edit::CheckCellSemantics;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::LockedYosysVersion;
using sigflow::graph_edit::LookupCell;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Cell(const std::string& type, std::initializer_list<const char*> pins) {
    Json connections = Json::array();
    for (const char* pin : pins) connections.push_back({{"pin", pin}});
    return {{"id", "c1"}, {"name", "$" + type}, {"cell_type", type},
            {"connections", connections}};
}

bool HasPin(const Json& entry, const char* pin) {
    for (const auto& item : entry.value("inputs", Json::array())) {
        if (item.get<std::string>() == pin) return true;
    }
    for (const auto& item : entry.value("outputs", Json::array())) {
        if (item.get<std::string>() == pin) return true;
    }
    return false;
}

}  // namespace

int main() {
    try {
        // (a) the registry is locked to a Yosys version and says so.
        {
            Check(LockedYosysVersion() == "0.49",
                  "u5.9/registry: the Yosys version is locked",
                  LockedYosysVersion());
            const Json registry = CellRegistry();
            Check(registry.value("locked", false), "u5.9/registry: the table is locked");
            Check(registry.value("yosys_version", "") == LockedYosysVersion(),
                  "u5.9/registry: the table carries its version");
            Check(registry["entries"].size() >= 30,
                  "u5.9/registry: the table covers the basic cells",
                  std::to_string(registry["entries"].size()));
        }
        // (b) every family the task book names is present.
        {
            const Json families = CellRegistry()["families"];
            for (const char* family : {"combinational", "mux", "word", "sequential",
                                       "memory", "mapped"}) {
                Check(families.contains(family) && families[family].get<int>() > 0,
                      std::string("u5.9/registry: the ") + family + " family exists",
                      families.dump().substr(0, 200));
            }
        }
        // (c) the gate semantics are the ones the engine edits.
        {
            const Json and_gate = LookupCell("$and");
            Check(and_gate.value("known", false) && and_gate.value("editable", false),
                  "u5.9/registry: $and is a known editable gate");
            Check(HasPin(and_gate, "A") && HasPin(and_gate, "B") && HasPin(and_gate, "Y"),
                  "u5.9/registry: $and has A, B and Y");
            const Json mux = LookupCell("$mux");
            Check(mux.value("family", "") == "mux" && HasPin(mux, "S"),
                  "u5.9/registry: $mux is a mux with a select");
            const Json dffe = LookupCell("$dffe");
            Check(dffe.value("family", "") == "sequential" && HasPin(dffe, "EN") &&
                      HasPin(dffe, "CLK"),
                  "u5.9/registry: $dffe carries its enable and clock");
            const Json memrd = LookupCell("$memrd");
            Check(memrd.value("family", "") == "memory" && !memrd.value("editable", true),
                  "u5.9/registry: a memory port is not editable in place");
        }
        // (d) an unknown type is opaque, never a generic cell with invented pins.
        {
            const Json unknown = LookupCell("$some_vendor_cell");
            Check(unknown.value("known", false) == false,
                  "u5.9/registry: an unknown type is not known");
            Check(unknown.value("opaque", false) && !unknown.value("editable", true),
                  "u5.9/registry: an unknown type is opaque");
            Check(unknown["inputs"].empty() && unknown["outputs"].empty(),
                  "u5.9/registry: no pins are invented for it",
                  unknown.dump().substr(0, 200));
            Check(unknown.value("note", "").find("no semantics") != std::string::npos,
                  "u5.9/registry: the note says no semantics are assumed");
        }
        // (e) a concrete cell is checked against the declared semantics.
        {
            const Json good = CheckCellSemantics(Cell("$and", {"A", "B", "Y"}));
            Check(good.value("ok", false) && good.value("family", "") == "combinational",
                  "u5.9/registry: a matching cell passes");
            const Json missing = CheckCellSemantics(Cell("$and", {"A", "Y"}));
            Check(!missing.value("ok", true) &&
                      missing["refusal"].value("code", "") == "registry.pin_mismatch",
                  "u5.9/registry: a missing pin is refused",
                  missing["refusal"].dump());
            Check(missing["missing"].size() == 1 &&
                      missing["missing"][0].get<std::string>() == "B",
                  "u5.9/registry: the missing pin is named",
                  missing["missing"].dump());
            const Json extra = CheckCellSemantics(Cell("$and", {"A", "B", "Y", "Z"}));
            Check(extra.value("ok", false) && extra["extra"].size() == 1,
                  "u5.9/registry: an undeclared pin is reported, not invented",
                  extra["extra"].dump());
        }
        // (f) a mapped cell refuses an in-place edit.
        {
            const Json mapped = CheckCellSemantics(Cell("$_DFF_P_", {"D", "C", "Q"}));
            Check(!mapped.value("ok", true) &&
                      mapped["refusal"].value("code", "") == "registry.mapped_is_opaque",
                  "u5.9/registry: a mapped cell refuses an in-place edit",
                  mapped["refusal"].dump());
            const Json unknown = CheckCellSemantics(Cell("$vendor_thing", {}));
            Check(unknown.value("ok", false) && unknown.value("opaque", false),
                  "u5.9/registry: an unknown cell is reported as opaque, not as an error",
                  unknown.dump().substr(0, 200));
            Check(unknown.value("advice", "").find("edit around it") != std::string::npos,
                  "u5.9/registry: the advice says to edit around it");
        }
        // (g) a cell without connections states the semantics without an instance check.
        {
            Json bare = {{"id", "c1"}, {"cell_type", "$mux"}};
            const Json result = CheckCellSemantics(bare);
            Check(result.value("ok", false) && result.value("known", false),
                  "u5.9/registry: a bare cell still gets its semantics",
                  result.dump().substr(0, 200));
            Check(result.value("note", "").find("no connections") != std::string::npos,
                  "u5.9/registry: the note says no instance was checked");
        }
        // (h) counts add up, and the registry is deterministic.
        {
            const Json registry = CellRegistry();
            const int total = registry["counts"].value("entries", 0);
            const int editable = registry["counts"].value("editable", 0);
            const int opaque = registry["counts"].value("opaque", 0);
            Check(editable + opaque == total,
                  "u5.9/registry: editable plus opaque equals the total",
                  registry["counts"].dump());
            Check(total == static_cast<int>(registry["entries"].size()),
                  "u5.9/registry: the count matches the entries");
            Check(CellRegistry().dump() == registry.dump(),
                  "u5.9/registry: two reads agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_registry_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_registry_test passed\n");
    return 0;
}
