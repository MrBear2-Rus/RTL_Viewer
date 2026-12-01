// U5.4: the logic family through the draft engine.  A constant is a reference to the
// synthetic 1'b0/1'b1 net (not an invented driver), an operator change is limited to the
// declared set, and a use-site rewire touches one branch.
#include <cstdio>
#include <string>

#include "graph_edit/draft.h"

using Json = nlohmann::json;
using sigflow::graph_edit::ApplyIntent;
using sigflow::graph_edit::DraftModel;
using sigflow::graph_edit::InitDraft;
using sigflow::graph_edit::UndoDraft;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Def(const std::string& id, const std::string& name, const Json& ports) {
    return {{"id", id},     {"name", name}, {"ports", ports},
            {"instances", Json::array()},    {"cells", Json::array()},
            {"attrs", Json::object()},       {"file", "rtl/design.v"}};
}

// A real graph net carries the bit ids it spans; the rewire compares those, not the
// declared width.
Json Net(const std::string& id, const std::string& name, int width = 1,
         std::initializer_list<int> bits = {0}) {
    Json bit_list = Json::array();
    for (const auto bit : bits) bit_list.push_back(bit);
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", width},
            {"bits", bit_list}};
}

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets,
          std::initializer_list<int> bits) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    Json bit_list = Json::array();
    for (const auto bit : bits) bit_list.push_back(bit);
    return {{"id", id}, {"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}, {"bits", bit_list}};
}

Json Cell(const std::string& id, const std::string& name, const std::string& type,
          const std::string& parent = "dtop") {
    return {{"id", id},
            {"name", name},
            {"parent", parent},
            {"cell_type", type},
            {"pins", Json::array()},
            {"source_unknown", false},
            {"source_ambiguous", false},
            {"origins", Json::array({{{"file", "top.v"},
                                      {"start", 10},
                                      {"end", 20},
                                      {"kind", "yosys-src"}}})}};
}

// top holds an $and cell with a two-bit output net, one instance pin (a) that can be
// tied to a constant, and a second consumer (b) for the use-site rewire.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({Def("dtop", "top", Json::array({"pa"})),
                                        Def("dleaf", "leaf", Json::array())})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}}})},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u0"},
                                              {"parent", "dtop"},
                                              {"module_ref", "leaf"},
                                              {"params", Json::object()}}})},
                  {"cells", Json::array({Cell("k1", "$and$1", "$and")})},
                  {"nets", Json::array({Net("na", "a", 1, {0}),
                                        Net("nm", "m", 2, {1, 2}),
                                        Net("ny", "y", 1, {3})})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "pa", "a", "input", {"na"}, {0}));
    graph["connections"].push_back(Conn("c2", "i1", "a", "input", {"na"}, {0}));
    graph["connections"].push_back(Conn("c3", "i1", "b", "input", {"nm"}, {1, 2}));
    graph["connections"].push_back(Conn("c4", "k1", "A", "input", {"na"}, {0}));
    graph["connections"].push_back(Conn("c5", "k1", "Y", "output", {"nm"}, {1}));
    return graph;
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

const Json* ConnectionOf(const DraftModel& draft, const std::string& owner,
                         const std::string& pin) {
    // Iterate the stored array by reference: `value()` returns a temporary and the
    // returned pointer would outlive it.
    static const Json kEmpty = Json::array();
    const Json& connections = draft.graph.contains("connections")
                                  ? draft.graph.at("connections")
                                  : kEmpty;
    for (const auto& conn : connections) {
        if (conn.value("owner", "") == owner && conn.value("pin", "") == pin)
            return &conn;
    }
    return nullptr;
}

}  // namespace

int main() {
    try {
        // (a) a constant binds a consuming pin to the synthetic net, on every bit.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("set_constant", {{"owner", "i1"},
                                                                        {"pin", "b"},
                                                                        {"value", "0"}}),
                                        &error);
            Check(ok, "u5.4/logic: a pin can be tied to a constant", error);
            const Json* conn = ConnectionOf(draft, "i1", "b");
            Check(conn != nullptr && conn->value("bits", Json::array()).size() == 2,
                  "u5.4/logic: the whole pin is bound");
            bool constant = false;
            for (const auto& net : conn->value("net_ids", Json::array())) {
                for (const auto& created : draft.graph.value("nets", Json::array())) {
                    if (created.value("id", "") != net.get<std::string>()) continue;
                    if (created.value("name", "") == "1'b0" &&
                        created.value("hide_name", false)) {
                        constant = true;
                    }
                }
            }
            Check(constant, "u5.4/logic: the pin references the hidden 1'b0 net");
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("value", "") == "0" &&
                      effect.value("constant", "") == "1'b0",
                  "u5.4/logic: the effect names the constant", effect.dump().substr(0, 200));
            bool noted = false;
            for (const auto& issue : draft.issues) {
                if (issue.value("code", "") == "CONSTANT_DRIVE") noted = true;
            }
            Check(noted, "u5.4/logic: the constant drive is reported as an info issue");
            Check(UndoDraft(&draft, &error), "u5.4/logic: the constant is undoable", error);
            // Before the constant, both bits of `b` came from the single net `m`; the
            // constant had replaced them with two entries of the same constant net, so
            // undo must bring back exactly one net id again.
            const Json* restored = ConnectionOf(draft, "i1", "b");
            bool back_to_m = false;
            if (restored != nullptr &&
                restored->value("net_ids", Json::array()).size() == 1) {
                for (const auto& net : draft.graph.at("nets")) {
                    if (net.value("id", "") ==
                            restored->value("net_ids", Json::array())[0].get<std::string>() &&
                        net.value("name", "") == "m") {
                        back_to_m = true;
                    }
                }
            }
            Check(back_to_m, "u5.4/logic: undo restores the previous net",
                  restored == nullptr
                      ? std::string("no connection")
                      : restored->value("net_ids", Json::array()).dump());
        }
        // (b) a driving pin cannot be tied to a constant.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("set_constant", {{"owner", "k1"},
                                                                        {"pin", "Y"},
                                                                        {"value", "1"}}),
                                        &error);
            Check(!ok, "u5.4/logic: a driving pin is refused");
            Check(error.find("driving pin") != std::string::npos,
                  "u5.4/logic: the refusal names the rule: " + error);
            error.clear();
            Check(!ApplyIntent(&draft, Intent("set_constant", {{"owner", "i1"},
                                                               {"pin", "b"},
                                                               {"value", "2"}}),
                               &error),
                  "u5.4/logic: a value other than 0/1 is refused");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("set_constant", {{"owner", "ghost"},
                                                               {"pin", "b"},
                                                               {"value", "0"}}),
                               &error),
                  "u5.4/logic: an unknown owner is refused");
        }
        // (c) replace_operator changes the operator inside the declared set.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("replace_operator", {{"cell", "k1"},
                                                                            {"op", "|"}}),
                                        &error);
            Check(ok, "u5.4/logic: an operator can be replaced", error);
            const Json* cell = nullptr;
            if (draft.graph.contains("cells") && draft.graph.at("cells").is_array()) {
                for (const auto& item : draft.graph.at("cells")) {
                    if (item.value("id", "") == "k1") cell = &item;
                }
            }
            Check(cell != nullptr && cell->value("cell_type", "") == "$or",
                  "u5.4/logic: the cell is now an $or",
                  cell == nullptr ? "" : cell->value("cell_type", ""));
            error.clear();
            Check(!ApplyIntent(&draft, Intent("replace_operator", {{"cell", "ghost"},
                                                                   {"op", "|"}}),
                               &error),
                  "u5.4/logic: an unknown cell is refused");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("replace_operator", {{"cell", "k1"},
                                                                   {"op", "??"}}),
                               &error),
                  "u5.4/logic: an operator outside the set is refused");
        }
        // (d) rewire_use_site points one branch at another net.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            // `operand` names the net that currently feeds the use-site and `signal`
            // names the replacement: a rewire is about nets, not pin labels.
            const bool ok = ApplyIntent(&draft, Intent("rewire_use_site", {{"cell", "k1"},
                                                                           {"operand", "a"},
                                                                           {"signal", "y"}}),
                                        &error);
            // The rewire names the net by its object id, not its display name: a name
            // can be ambiguous, an id cannot.
            Check(ok, "u5.4/logic: a use-site can be rewired", error);
            const Json* conn = ConnectionOf(draft, "k1", "A");
            Check(conn != nullptr, "u5.4/logic: the rewired connection still exists");
            bool on_y = false;
            for (const auto& net : conn->value("net_ids", Json::array())) {
                for (const auto& candidate : draft.graph.at("nets")) {
                    if (candidate.value("id", "") == net.get<std::string>() &&
                        candidate.value("name", "") == "y") {
                        on_y = true;
                    }
                }
            }
            Check(on_y, "u5.4/logic: the operand now reads the named net",
                  conn->value("net_ids", Json::array()).dump());
        }
        // (e) the family records each operation for the save page.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            ApplyIntent(&draft, Intent("set_constant", {{"owner", "i1"}, {"pin", "a"},
                                                        {"value", "1"}}), &error);
            ApplyIntent(&draft, Intent("replace_operator", {{"cell", "k1"},
                                                            {"op", "^"}}), &error);
            Check(draft.ops.size() == 2, "u5.4/logic: two operations are recorded",
                  std::to_string(draft.ops.size()));
            Check(draft.ops[0]["intent"].value("kind", "") == "set_constant" &&
                      draft.ops[1]["intent"].value("kind", "") == "replace_operator",
                  "u5.4/logic: the logic family is listed in order");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_logic_family_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_logic_family_test passed\n");
    return 0;
}
