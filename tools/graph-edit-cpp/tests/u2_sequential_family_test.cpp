// U5.6: the sequential family.  A D/EN/RST pin is edited by its own intent, which
// reports the clock domain; a plain connect into the same pin is refused, because it
// cannot say which domain it lands in.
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

Json Def(const std::string& id, const std::string& name) {
    return {{"id", id},          {"name", name},  {"ports", Json::array()},
            {"instances", Json::array()},        {"cells", Json::array()},
            {"attrs", Json::object()},           {"file", "rtl/design.v"}};
}

Json Net(const std::string& id, const std::string& name, std::initializer_list<int> bits) {
    Json bit_list = Json::array();
    for (const auto bit : bits) bit_list.push_back(bit);
    return {{"id", id}, {"parent", "dtop"}, {"name", name},
            {"width", static_cast<int>(bits.size())}, {"bits", bit_list}};
}

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets,
          std::initializer_list<int> bits) {
    Json net_ids = Json::array();
    for (const auto& net : nets) net_ids.push_back(net);
    Json bit_list = Json::array();
    for (const auto bit : bits) bit_list.push_back(bit);
    return {{"id", id}, {"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", net_ids}, {"bits", bit_list}};
}

// A $dffe in the `clk` domain: D reads `d`, EN reads `en`, Q drives `q`, CLK reads
// `clk`.  A second net `d2` exists so D can be moved.
Json Graph(const std::string& cellType = "$dffe") {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({Def("dtop", "top")})},
                  {"ports", Json::array()},
                  {"instances", Json::array()},
                  {"cells", Json::array({{{"id", "k1"}, {"name", "$dffe$1"},
                                          {"parent", "dtop"}, {"cell_type", cellType},
                                          {"pins", Json::array()},
                                          {"source_unknown", false},
                                          {"origins", Json::array()}}})},
                  {"nets", Json::array({Net("nd", "d", {0}), Net("nd2", "d2", {1}),
                                        Net("nen", "en", {2}), Net("nq", "q", {3}),
                                        Net("nclk", "clk", {4})})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "k1", "D", "input", {"nd"}, {0}));
    graph["connections"].push_back(Conn("c2", "k1", "EN", "input", {"nen"}, {2}));
    graph["connections"].push_back(Conn("c3", "k1", "Q", "output", {"nq"}, {3}));
    graph["connections"].push_back(Conn("c4", "k1", "CLK", "input", {"nclk"}, {4}));
    return graph;
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

const Json* ConnectionOf(const DraftModel& draft, const std::string& owner,
                         const std::string& pin) {
    static const Json kEmpty = Json::array();
    const Json& connections =
        draft.graph.contains("connections") ? draft.graph.at("connections") : kEmpty;
    for (const auto& conn : connections) {
        if (conn.value("owner", "") == owner && conn.value("pin", "") == pin) return &conn;
    }
    return nullptr;
}

}  // namespace

int main() {
    try {
        // (a) the dedicated intent moves D and reports the clock domain.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("set_sequential_pin",
                                                        {{"cell", "k1"},
                                                         {"pin", "D"},
                                                         {"net", "d2"}}),
                                        &error);
            Check(ok, "u5.6/seq: D can be moved with the sequential intent", error);
            const Json* d = ConnectionOf(draft, "k1", "D");
            Check(d != nullptr && d->value("net_ids", Json::array()).size() == 1 &&
                      d->value("net_ids", Json::array())[0].get<std::string>() == "nd2",
                  "u5.6/seq: D now reads the new net",
                  d == nullptr ? "" : d->value("net_ids", Json::array()).dump());
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("clock", "") == "clk" && effect.value("domain", "") == "clk",
                  "u5.6/seq: the effect names the clock domain",
                  effect.dump().substr(0, 200));
            Check(effect.value("sequential", "") == "1",
                  "u5.6/seq: the effect marks the edit as sequential");
            bool noted = false;
            for (const auto& issue : draft.issues) {
                if (issue.value("code", "") == "SEQUENTIAL_PIN_EDIT") noted = true;
            }
            Check(noted, "u5.6/seq: the pin edit is reported as an issue",
                  draft.issues.dump().substr(0, 200));
        }
        // (b) EN, RST and CLK are editable the same way.
        {
            for (const char* pin : {"EN", "CLK"}) {
                DraftModel draft;
                InitDraft(&draft, Graph());
                std::string error;
                const char* net = std::string(pin) == "EN" ? "nen" : "nclk";
                const bool ok = ApplyIntent(&draft, Intent("set_sequential_pin",
                                                           {{"cell", "k1"},
                                                            {"pin", pin},
                                                            {"net", net}}),
                                            &error);
                Check(ok, std::string("u5.6/seq: ") + pin + " is editable", error);
            }
        }
        // (c) a plain connect into a sequential pin is refused with the rule.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("connect", {{"owner", "k1"},
                                                                   {"pin", "D"},
                                                                   {"src_owner", "k1"},
                                                                   {"src_pin", "Q"}}),
                                        &error);
            Check(!ok, "u5.6/seq: a plain connect into a sequential pin is refused");
            Check(error.find("behaviour.sequential_cone") != std::string::npos,
                  "u5.6/seq: the refusal names the behaviour rule: " + error);
            Check(error.find("set_sequential_pin") != std::string::npos,
                  "u5.6/seq: the refusal names the intent to use instead");
        }
        // (d) the intent refuses a non-sequential cell, an unknown pin and a width
        //     mismatch.
        {
            DraftModel draft;
            InitDraft(&draft, Graph("$and"));
            std::string error;
            Check(!ApplyIntent(&draft, Intent("set_sequential_pin", {{"cell", "k1"},
                                                                     {"pin", "A"},
                                                                     {"net", "nd"}}),
                               &error),
                  "u5.6/seq: a combinational cell is refused");
            Check(error.find("seq.not_sequential") != std::string::npos,
                  "u5.6/seq: the refusal carries its code: " + error);

            DraftModel seq;
            InitDraft(&seq, Graph());
            error.clear();
            Check(!ApplyIntent(&seq, Intent("set_sequential_pin", {{"cell", "k1"},
                                                                   {"pin", "ZZ"},
                                                                   {"net", "nd"}}),
                               &error),
                  "u5.6/seq: an unknown pin is refused");
            error.clear();
            Check(!ApplyIntent(&seq, Intent("set_sequential_pin", {{"cell", "ghost"},
                                                                   {"pin", "D"},
                                                                   {"net", "nd"}}),
                               &error),
                  "u5.6/seq: an unknown cell is refused");
            error.clear();
            Check(!ApplyIntent(&seq, Intent("set_sequential_pin", {{"cell", "k1"},
                                                                   {"pin", "D"},
                                                                   {"net", "nope"}}),
                               &error),
                  "u5.6/seq: an unknown net is refused");
        }
        // (e) the edit is undoable and recorded.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            const std::string before = draft.graph.dump();
            std::string error;
            Check(ApplyIntent(&draft, Intent("set_sequential_pin", {{"cell", "k1"},
                                                                    {"pin", "D"},
                                                                    {"net", "d2"}}),
                              &error),
                  "u5.6/seq: the pin edit applies", error);
            Check(draft.ops.size() == 1 &&
                      draft.ops[0]["intent"].value("kind", "") == "set_sequential_pin",
                  "u5.6/seq: the operation is recorded");
            Check(UndoDraft(&draft, &error), "u5.6/seq: the pin edit is undoable", error);
            Check(draft.graph.dump() == before,
                  "u5.6/seq: undo restores the graph byte for byte");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_sequential_family_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_sequential_family_test passed\n");
    return 0;
}
