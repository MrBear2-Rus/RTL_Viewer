// The operations with the thinnest coverage: set_param, delete_port, disconnect,
// rewire_use_site, cross_paste.
//
// Each was referenced once or twice in the whole test tree, and two rounds ago that pattern
// hid a composite path that could not run at all. These are unit tests with a hand-built
// graph: the three that are cheap to drive get a full apply/undo round trip, the two that
// need a whole source project at least get their argument contract pinned.
#include <cstdio>
#include <string>
#include <vector>

#include "graph_edit/draft.h"
#include "u2_test_support.h"

using namespace sigflow::graph_edit;
using Json = nlohmann::json;

namespace {

void Check(bool condition, const std::string& label) { u2_test::Check(condition, label); }

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

// top holds one cell and one instance of a leaf; the cell's A operand is wired to net a,
// and port a is wired to the same net, so there is something to disconnect and rewire.
Json Graph() {
    Json leaf = {{"id", "dleaf"},      {"name", "leaf"},   {"ports", Json::array({"dla"})},
                 {"instances", Json::array()}, {"cells", Json::array()},
                 {"attrs", Json::object()}, {"file", "rtl/design.v"}, {"kind", "def"}};
    Json top = {{"id", "dtop"},       {"name", "top"},    {"ports", Json::array({"dpa", "dpy", "dpl"})},
                {"instances", Json::array({"di1"})}, {"cells", Json::array({"dcell"})},
                {"attrs", Json::object()}, {"file", "rtl/design.v"}, {"kind", "def"}};
    Json instance = {{"id", "di1"}, {"name", "u_leaf"}, {"parent", "dtop"},
                     {"module_ref", "leaf"}, {"specialization", ""},
                     {"params", Json{{"W", "4"}}}};
    Json cell = {{"id", "dcell"}, {"name", "u_cell"}, {"parent", "dtop"},
                 {"cell_type", "add"}, {"params", Json::object()}};
    return {{"schema", "sigflow.sgraph/1"},
            {"version", "v1"},
            {"top", "dtop"},
            {"defs", Json::array({top, leaf})},
            {"ports", Json::array({{{"id", "dpa"}, {"name", "a"}, {"parent", "dtop"},
                                    {"direction", "input"}, {"width", 1}},
                                   {{"id", "dpy"}, {"name", "y"}, {"parent", "dtop"},
                                    {"direction", "output"}, {"width", 1}},
                                   {{"id", "dpl"}, {"name", "spare"}, {"parent", "dtop"},
                                    {"direction", "input"}, {"width", 1}},
                                   {{"id", "dla"}, {"name", "la"}, {"parent", "dleaf"},
                                    {"direction", "input"}, {"width", 1}}})},
            {"instances", Json::array({instance})},
            {"cells", Json::array({cell})},
            {"nets", Json::array({{{"id", "na"}, {"name", "a"}, {"parent", "dtop"}, {"width", 1},
                                   {"bits", Json::array()}},
                                  {{"id", "nb"}, {"name", "b"}, {"parent", "dtop"}, {"width", 1},
                                   {"bits", Json::array()}}})},
            {"usesites", Json::array({{{"id", "u1"}, {"parent", "dtop"}, {"connection", "c_pa"},
                                       {"net", "na"}, {"owner", "dpa"}, {"pin", "a"},
                                       {"bit", 10}, {"bit_index", 0}, {"declared_index", 0},
                                       {"direction", "input"},
                                       {"range", {{"direction", "descending"}, {"lsb", 0},
                                                  {"msb", 0}, {"width", 1}}}}})},
            {"connections", Json::array({{{"id", "c_pa"}, {"parent", "dtop"}, {"owner", "dpa"},
                                          {"pin", "a"}, {"direction", "input"},
                                          {"net_ids", Json::array({"na"})}, {"bits", Json::array()}},
                                         {{"id", "c_py"}, {"parent", "dtop"}, {"owner", "dpy"},
                                          {"pin", "y"}, {"direction", "output"},
                                          {"net_ids", Json::array({"na"})}, {"bits", Json::array()}},
                                         {{"id", "c_cell"}, {"parent", "dtop"}, {"owner", "dcell"},
                                          {"pin", "A"}, {"direction", "input"},
                                          {"net_ids", Json::array({"na"})}, {"bits", Json::array()}}})}};
}

const Json* FindById(const DraftModel& draft, const char* table, const std::string& id) {
    if (!draft.graph.contains(table) || !draft.graph.at(table).is_array()) return nullptr;
    for (const auto& entry : draft.graph.at(table))
        if (entry.value("id", std::string{}) == id) return &entry;
    return nullptr;
}

std::vector<std::string> PortIds(const DraftModel& draft, const std::string& module) {
    std::vector<std::string> ids;
    if (!draft.graph.contains("defs")) return ids;
    for (const auto& definition : draft.graph.at("defs"))
        if (definition.value("id", std::string{}) == module)
            for (const auto& id : definition.value("ports", Json::array()))
                ids.push_back(id.get<std::string>());
    return ids;
}

bool Has(const std::vector<std::string>& values, const std::string& wanted) {
    for (const auto& value : values)
        if (value == wanted) return true;
    return false;
}

int NetCount(const DraftModel& draft, const std::string& connection_id) {
    const Json* connection = FindById(draft, "connections", connection_id);
    if (connection == nullptr) return -1;
    return static_cast<int>(connection->value("net_ids", Json::array()).size());
}

}  // namespace

int main() {
    // ---- set_param changes an instance parameter and undo puts it back ---------
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool applied = ApplyIntent(
            &draft, Intent("set_param", {{"instance", "di1"}, {"name", "W"}, {"value", "8"}}), &error);
        Check(applied, "u5.11: set_param applies, " + error);
        if (applied) {
            const Json* instance = FindById(draft, "instances", "di1");
            Check(instance != nullptr && instance->value("params", Json::object()).value("W", "") == "8",
                  "u5.11: the parameter changed");
            Check(UndoDraft(&draft, &error), "u5.11: undo succeeds, " + error);
            instance = FindById(draft, "instances", "di1");
            Check(instance != nullptr && instance->value("params", Json::object()).value("W", "") == "4",
                  "u5.11: undo restores the parameter");
        }
    }

    // ---- delete_port removes the port from its definition, undo restores it ----
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        Check(Has(PortIds(draft, "dtop"), "dpl"), "u5.11: the fixture has the spare port");
        std::string error;
        const bool applied =
            ApplyIntent(&draft, Intent("delete_port", {{"module", "dtop"}, {"name", "spare"}}), &error);
        Check(applied, "u5.11: delete_port applies, " + error);
        if (applied) {
            Check(!Has(PortIds(draft, "dtop"), "dpl"), "u5.11: the port left the definition");
            Check(FindById(draft, "ports", "dpl") == nullptr, "u5.11: the port object is gone");
            Check(UndoDraft(&draft, &error), "u5.11: undo succeeds, " + error);
            Check(Has(PortIds(draft, "dtop"), "dpl"), "u5.11: undo restores the port in its definition");
            Check(FindById(draft, "ports", "dpl") != nullptr, "u5.11: undo restores the port object");
        }
    }

    // ---- disconnect clears a port's pin; a synthesized cell input is refused -----
    // The supported case is a port: the graph can be written back to RTL for it. A cell's
    // input pin is refused today because the writeback does not exist yet, and that refusal
    // is part of the contract until it does.
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        Check(NetCount(draft, "c_py") == 1, "u5.11: the output port starts connected");
        std::string error;
        // An output port's connection is a sink, so it can be removed; an input port drives
        // its net and is refused below.
        const bool applied =
            ApplyIntent(&draft, Intent("disconnect", {{"owner", "dpy"}, {"pin", "y"}}), &error);
        Check(applied, "u5.11: disconnect applies to a sink, " + error);
        if (applied) {
            Check(NetCount(draft, "c_py") == 0, "u5.11: the pin has no net afterwards");
            Check(UndoDraft(&draft, &error), "u5.11: undo succeeds, " + error);
            Check(NetCount(draft, "c_py") == 1, "u5.11: undo restores the connection");
        }
    }
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool refused =
            !ApplyIntent(&draft, Intent("disconnect", {{"owner", "dcell"}, {"pin", "A"}}), &error);
        Check(refused, "u5.11: disconnecting a synthesized cell input is refused");
        Check(error.find("writeback") != std::string::npos,
              "u5.11: the refusal names the writeback limitation, got '" + error + "'");
    }
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        // An input port drives its net inside the module, so removing its connection would
        // leave that net with nothing behind it.
        const bool refused =
            !ApplyIntent(&draft, Intent("disconnect", {{"owner", "dpa"}, {"pin", "a"}}), &error);
        Check(refused, "u5.11: disconnecting a driver is refused");
        Check(error.find("undriven") != std::string::npos,
              "u5.11: the refusal says why, got '" + error + "'");
    }

    // ---- set_port: a direction flip is one of the four fields it owns ----
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool applied = ApplyIntent(
            &draft, {{"kind", "set_port"},
                     {"args", {{"module", "dtop"}, {"name", "a"}, {"direction", "output"}}}},
            &error);
        Check(applied, "u5.12: set_port applies, " + error);
        const Json* port = FindById(draft, "ports", "dpa");
        Check(port != nullptr && port->value("direction", "") == "output",
              "u5.12: set_port turns an input port into an output, got '" +
                  (port ? port->value("direction", std::string{}) : std::string{"<null>"}) + "'");
    }

    // ---- rename_port: the declaration and every place that names it move together ----
    // The write-back replaces one identifier per place, so the graph edit must leave exactly
    // those places changed: the port's name, its own connection's pin, and every use site.
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool applied =
            ApplyIntent(&draft, Intent("rename_port", {{"module", "dtop"}, {"from", "a"},
                                                       {"to", "data_a"}}), &error);
        Check(applied, "u5.11: rename_port applies, " + error);
        if (applied) {
            const Json* port = FindById(draft, "ports", "dpa");
            Check(port != nullptr && port->value("name", "") == "data_a",
                  "u5.11: the port carries the new name");
            const Json* connection = FindById(draft, "connections", "c_pa");
            Check(connection != nullptr && connection->value("pin", "") == "data_a",
                  "u5.11: the port's own connection names the new pin");
            bool pinned_everywhere = true;
            if (draft.graph.contains("usesites"))
                for (const auto& use : draft.graph.at("usesites"))
                    if (use.value("owner", "") == "dpa" && use.value("pin", "") != "data_a")
                        pinned_everywhere = false;
            Check(pinned_everywhere, "u5.11: every use site names the new pin");
            Check(UndoDraft(&draft, &error), "u5.11: the rename can be undone, " + error);
            port = FindById(draft, "ports", "dpa");
            Check(port != nullptr && port->value("name", "") == "a",
                  "u5.11: undo restores the old name");
        }
    }
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool clash =
            !ApplyIntent(&draft, Intent("rename_port", {{"module", "dtop"}, {"from", "a"},
                                                        {"to", "spare"}}), &error);
        Check(clash && error.find("already has a port") != std::string::npos,
              "u5.11: renaming onto an existing port is refused, got '" + error + "'");
        std::string second;
        const bool illegal =
            !ApplyIntent(&draft, Intent("rename_port", {{"module", "dtop"}, {"from", "a"},
                                                        {"to", "2bad"}}), &second);
        Check(illegal && second.find("not a legal identifier") != std::string::npos,
              "u5.11: an illegal name is refused, got '" + second + "'");
        std::string third;
        const bool absent =
            !ApplyIntent(&draft, Intent("rename_port", {{"module", "dtop"}, {"from", "zzz"},
                                                        {"to", "y"}}), &third);
        Check(absent && third.find("has no port named") != std::string::npos,
              "u5.11: an unknown port is refused, got '" + third + "'");
    }

    // ---- rewire_use_site and cross_paste: recognised, and they name what is missing --
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool refused = !ApplyIntent(
            &draft, Intent("rewire_use_site", {{"cell", "dcell"}, {"operand", "A"}, {"signal", "nope"}}),
            &error);
        Check(refused, "u5.11: rewiring to an absent signal is refused");
        Check(error.find("absent or ambiguous") != std::string::npos,
              "u5.11: the refusal names the signal, got '" + error + "'");
    }
    {
        DraftModel draft;
        InitDraft(&draft, Graph());
        std::string error;
        const bool refused = !ApplyIntent(&draft, Intent("cross_paste", Json::object()), &error);
        Check(refused, "u5.11: cross_paste without a source project is refused");
        Check(error.find("source project graph") != std::string::npos,
              "u5.11: the refusal names the missing source, got '" + error + "'");
    }

    return u2_test::Summary("structural_ops_test");
}
