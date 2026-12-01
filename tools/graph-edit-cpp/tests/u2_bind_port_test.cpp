// U5.3: BindPort and the inout rule.  A port carries one signal; the net is created only
// when it does not exist, and an inout pin is refused by name rather than being sorted
// into "driving" or "loading" by a guess.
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
    return {{"id", id},      {"name", name}, {"ports", ports},
            {"instances", Json::array()},    {"cells", Json::array()},
            {"attrs", Json::object()},       {"file", "rtl/design.v"}};
}

Json Port(const std::string& id, const std::string& name, const std::string& direction,
          int width) {
    return {{"id", id}, {"name", name}, {"parent", "dtop"}, {"direction", direction},
            {"width", width}};
}

Json Net(const std::string& id, const std::string& name, int width = 1) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", width},
            {"bits", Json::array()}};
}

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}, {"bits", Json::array()}};
}

// top has an input port pa (1 bit), an output port py (2 bits), an inout port pz, and a
// signal `a_sig` that exists in the definition but is not on any port yet.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({Def("dtop", "top",
                                            Json::array({"pa", "py", "pz"}))})},
                  {"ports", Json::array({Port("pa", "a", "input", 1),
                                         Port("py", "y", "output", 2),
                                         Port("pz", "z", "inout", 1)})},
                  {"instances", Json::array()}, {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a", 1), Net("nsig", "a_sig", 1),
                                        Net("nwide", "wide", 4)})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("c2", "py", "y", "output", {}));
    graph["connections"].push_back(Conn("c3", "pz", "z", "inout", {}));
    return graph;
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

const Json* PortConnection(const DraftModel& draft, const std::string& port_id) {
    static const Json kEmpty = Json::array();
    const Json& connections =
        draft.graph.contains("connections") ? draft.graph.at("connections") : kEmpty;
    for (const auto& conn : connections) {
        if (conn.value("owner", "") == port_id) return &conn;
    }
    return nullptr;
}

int NetCount(const DraftModel& draft) {
    return static_cast<int>(draft.graph.value("nets", Json::array()).size());
}

}  // namespace

int main() {
    try {
        // (a) binding an existing signal to a port.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("bind_port", {{"module", "top"},
                                                                     {"port", "a"},
                                                                     {"signal", "a_sig"}}),
                                        &error);
            Check(ok, "u5.3/bind: a signal binds to a port", error);
            const Json* conn = PortConnection(draft, "pa");
            Check(conn != nullptr && conn->value("net_ids", Json::array()).size() == 1,
                  "u5.3/bind: the port now carries the signal",
                  conn == nullptr ? "" : conn->value("net_ids", Json::array()).dump());
            bool on_sig = false;
            for (const auto& net : conn->value("net_ids", Json::array())) {
                if (net.get<std::string>() == "nsig") on_sig = true;
            }
            Check(on_sig, "u5.3/bind: the bound net is the requested one");
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("bound", "") == "1" &&
                      effect.value("created_net", "") == "0",
                  "u5.3/bind: the effect says it reused a net",
                  effect.dump().substr(0, 220));
            Check(effect.value("width", "") == "1",
                  "u5.3/bind: the port width is reported");
        }
        // (b) binding a signal that does not exist creates it.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            const int before = NetCount(draft);
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("bind_port", {{"module", "top"},
                                                                     {"port", "a"},
                                                                     {"signal", "brand_new"}}),
                                        &error);
            Check(ok, "u5.3/bind: a missing signal is created", error);
            Check(NetCount(draft) == before + 1,
                  "u5.3/bind: exactly one net was added",
                  std::to_string(NetCount(draft) - before));
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("created_net", "") == "1",
                  "u5.3/bind: the effect says the net was created");
        }
        // (c) a width mismatch is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("bind_port", {{"module", "top"},
                                                                     {"port", "y"},
                                                                     {"signal", "wide"}}),
                                        &error);
            Check(!ok, "u5.3/bind: a four-bit signal cannot bind a two-bit port");
            Check(error.find("bits") != std::string::npos,
                  "u5.3/bind: the refusal states both widths: " + error);
            Check(draft.ops.empty(), "u5.3/bind: a refused bind records nothing");
        }
        // (d) an inout port is refused by name.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("bind_port", {{"module", "top"},
                                                                     {"port", "z"},
                                                                     {"signal", "a_sig"}}),
                                        &error);
            Check(!ok, "u5.3/bind: an inout port cannot be bound");
            Check(error.find("bind.inout_unsupported") != std::string::npos,
                  "u5.3/bind: the refusal carries its code: " + error);
        }
        // (e) connect through an inout pin is refused with its own code.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(&draft, Intent("connect", {{"owner", "pz"},
                                                                    {"pin", "z"},
                                                                    {"src_owner", "pa"},
                                                                    {"src_pin", "a"}}),
                                        &error);
            Check(!ok, "u5.3/bind: a connection through an inout pin is refused");
            Check(error.find("connect.inout_unsupported") != std::string::npos,
                  "u5.3/bind: the connect refusal names inout: " + error);
        }
        // (f) unknown module and unknown port are refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Check(!ApplyIntent(&draft, Intent("bind_port", {{"module", "ghost"},
                                                             {"port", "a"},
                                                             {"signal", "x"}}),
                               &error),
                  "u5.3/bind: an unknown module is refused");
            error.clear();
            Check(!ApplyIntent(&draft, Intent("bind_port", {{"module", "top"},
                                                             {"port", "nope"},
                                                             {"signal", "a_sig"}}),
                               &error),
                  "u5.3/bind: an unknown port is refused");
        }
        // (g) a bind is undoable and recorded.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            const std::string before = draft.graph.dump();
            std::string error;
            Check(ApplyIntent(&draft, Intent("bind_port", {{"module", "top"},
                                                            {"port", "a"},
                                                            {"signal", "a_sig"}}),
                              &error),
                  "u5.3/bind: the bind applies", error);
            Check(draft.ops.size() == 1 &&
                      draft.ops[0]["intent"].value("kind", "") == "bind_port",
                  "u5.3/bind: the operation is recorded");
            Check(UndoDraft(&draft, &error), "u5.3/bind: the bind is undoable", error);
            Check(draft.graph.dump() == before,
                  "u5.3/bind: undo restores the graph byte for byte");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_bind_port_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_bind_port_test passed\n");
    return 0;
}
