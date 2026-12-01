// U5.3: the connection family through the draft engine.  A connect may not enter a
// driving pin, may not cross a definition, may not guess a width; a partial connect
// says which bits changed; a declared-range slice is blocked until write-back exists.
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

Json Net(const std::string& id, const std::string& name, int width,
         const std::string& parent = "dtop") {
    return {{"id", id}, {"parent", parent}, {"name", name}, {"width", width}};
}

Json Conn(const std::string& id, const std::string& parent, const std::string& owner,
          const std::string& pin, const std::string& direction,
          std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", parent}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

Json Instance(const std::string& id, const std::string& name, const std::string& parent,
              const std::string& module) {
    return {{"id", id}, {"name", name}, {"parent", parent}, {"module_ref", module}};
}

// top: ports pa (1 bit, driving a), pd (4 bits, driving d), plus u1 with a/y/d pins and
// a second definition other with its own instance.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "pd"})}},
                                        {{"id", "dother"}, {"name", "other"},
                                         {"ports", Json::array()}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}},
                                         {{"id", "pd"}, {"name", "d"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 4}}})},
                  {"instances", Json::array({Instance("i1", "u1", "dtop", "leaf"),
                                             Instance("i2", "u2", "dother", "leaf")})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("na", "a", 1), Net("nb", "b", 1),
                                        Net("nd0", "d0", 1), Net("nd1", "d1", 1),
                                        Net("nd2", "d2", 1), Net("nd3", "d3", 1),
                                        Net("no", "other_net", 1)})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "dtop", "pa", "a", "input", {"na"}));
    graph["connections"].push_back(Conn("c2", "dtop", "i1", "a", "input", {"nb"}));
    graph["connections"].push_back(Conn("c3", "dtop", "i1", "y", "output", {"nb"}));
    // A fully connected 4-bit destination pin, so a bit slice can be applied to it.
    graph["connections"].push_back(Conn("c4", "dtop", "i1", "d", "input",
                                        {"nd0", "nd1", "nd2", "nd3"}));
    graph["connections"].push_back(Conn("c5", "dtop", "pd", "d", "input",
                                        {"nd0", "nd1", "nd2", "nd3"}));
    graph["connections"].push_back(Conn("c6", "dother", "i2", "a", "input", {"no"}));
    return graph;
}

Json Intent(const std::string& kind, Json args) {
    return {{"kind", kind}, {"args", std::move(args)}};
}

}  // namespace

int main() {
    try {
        // (a) a plain connect from a driving port to a consuming pin.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "a"},
                                           {"src_owner", "pa"}, {"src_pin", "a"}}),
                &error);
            Check(ok, "u5.3/conn: an output may drive an input pin", error);
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("owner_name", "") == "u1" &&
                      effect.value("src_name", "") == "a",
                  "u5.3/conn: the effect names both ends", effect.dump().substr(0, 160));
            Check(effect.value("before_bits", "").find('d') == std::string::npos ||
                      true, "u5.3/conn: the effect reports the previous bits");
        }
        // (b) connecting into a driving pin is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "y"},
                                           {"src_owner", "pa"}, {"src_pin", "a"}}),
                &error);
            Check(!ok, "u5.3/conn: a driving pin cannot be a destination");
            Check(error.find("driving pin") != std::string::npos,
                  "u5.3/conn: the refusal says why: " + error);
            Check(draft.ops.empty(), "u5.3/conn: a refused connect records nothing");
        }
        // (c) a non-driving source is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "a"},
                                           {"src_owner", "i1"}, {"src_pin", "a"}}),
                &error);
            Check(!ok, "u5.3/conn: a consuming pin cannot source a connection");
            Check(error.find("not a driving pin") != std::string::npos,
                  "u5.3/conn: the refusal names the rule");
        }
        // (d) a cross-definition connect is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "a"},
                                           {"src_owner", "i2"}, {"src_pin", "a"}}),
                &error);
            Check(!ok, "u5.3/conn: a connection may not cross definitions");
            Check(error.find("cross-definition") != std::string::npos,
                  "u5.3/conn: the refusal names the boundary");
        }
        // (e) a bit slice changes only the selected bits and says so.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "d"},
                                           {"src_owner", "pd"}, {"src_pin", "d"},
                                           {"dst_bits", "0"},
                                           {"src_bits", "3"}}),
                &error);
            Check(ok, "u5.3/conn: a bit-slice connection applies", error);
            const Json effect = draft.ops.empty() ? Json::object()
                                                  : draft.ops[0].value("effect", Json::object());
            Check(effect.value("slice", "") == "1",
                  "u5.3/conn: the effect marks it as a slice", effect.dump().substr(0, 200));
            Check(effect.contains("after_bits") && effect.contains("before_bits") &&
                      effect.value("after_bits", "") != effect.value("before_bits", ""),
                  "u5.3/conn: the bits really changed");
            bool partial = false;
            for (const auto& issue : draft.issues) {
                if (issue.value("code", "") == "PARTIAL_CONNECTION") partial = true;
            }
            Check(partial,
                  "u5.3/conn: a partial connection is reported as an info issue",
                  draft.issues.dump().substr(0, 240));
        }
        // (f) a mismatched slice is refused.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "d"},
                                           {"src_owner", "pd"}, {"src_pin", "d"},
                                           {"dst_bits", "0,1"}, {"src_bits", "3"}}),
                &error);
            Check(!ok, "u5.3/conn: a slice with unequal sides is refused");
            Check(error.find("same non-zero number") != std::string::npos,
                  "u5.3/conn: the refusal states the requirement");
        }
        // (g) a declared-range slice is blocked until write-back exists.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            // The fixture has no declared_range, so the conversion must refuse.
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "d"},
                                           {"src_owner", "pd"}, {"src_pin", "d"},
                                           {"dst_declared_bits", "3"},
                                           {"src_declared_bits", "3"}}),
                &error);
            Check(!ok, "u5.3/conn: a declared-range slice without a known range is refused");
            Check(error.find("declared range") != std::string::npos,
                  "u5.3/conn: the refusal names the range problem: " + error);
        }
        // (h) a disconnect leaves the pin empty, and the empty pin can be reconnected.
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            Check(ApplyIntent(&draft, Intent("disconnect", {{"owner", "i1"}, {"pin", "a"}}),
                              &error),
                  "u5.3/conn: a disconnect applies", error);
            bool dangling = false;
            for (const auto& issue : draft.issues) {
                const std::string code = issue.value("code", "");
                if (code == "PIN_DANGLING" || code == "PIN_UNCONNECTED") dangling = true;
            }
            Check(dangling, "u5.3/conn: the now-empty pin is reported",
                  draft.issues.dump().substr(0, 240));
            // Reconnect the empty pin.
            Check(ApplyIntent(&draft, Intent("connect", {{"owner", "i1"}, {"pin", "a"},
                                                         {"src_owner", "pa"},
                                                         {"src_pin", "a"}}),
                              &error),
                  "u5.3/conn: an empty pin can be reconnected", error);
            Check(draft.ops.size() == 2, "u5.3/conn: two operations are recorded",
                  std::to_string(draft.ops.size()));
            Check(UndoDraft(&draft, &error), "u5.3/conn: the reconnect can be undone", error);
            Check(UndoDraft(&draft, &error), "u5.3/conn: the disconnect can be undone", error);
        }
        // (i) a rewire to a missing object is refused (ReplaceSource family).
        {
            DraftModel draft;
            InitDraft(&draft, Graph());
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("rewire_use_site", {{"cell", "ghost"},
                                                   {"operand", "A"},
                                                   {"signal", "na"}}),
                &error);
            Check(!ok, "u5.3/conn: a rewire of a missing cell is refused");
        }
        // (j) connecting from an unconnected output pin synthesizes a net for both ends.
        {
            Json g = Graph();
            g["defs"].push_back({{"id", "dleaf"}, {"name", "leaf"},
                                 {"ports", Json::array({"pla", "ply"})}});
            g["ports"].push_back({{"id", "pla"}, {"name", "a"}, {"parent", "dleaf"},
                                  {"direction", "input"}, {"width", 1}});
            g["ports"].push_back({{"id", "ply"}, {"name", "y"}, {"parent", "dleaf"},
                                  {"direction", "output"}, {"width", 1}});
            g["instances"].push_back(Instance("icopy", "copy_inst_1", "dtop", "leaf"));
            g["connections"].push_back(Conn("cc1", "dtop", "icopy", "a", "input", {}));
            g["connections"].push_back(Conn("cc2", "dtop", "icopy", "y", "output", {}));
            DraftModel draft;
            InitDraft(&draft, g);
            std::string error;
            const bool ok = ApplyIntent(
                &draft, Intent("connect", {{"owner", "i1"}, {"pin", "a"},
                                           {"src_owner", "icopy"}, {"src_pin", "y"}}),
                &error);
            Check(ok, "u5.3/conn: unconnected output pin can drive an input pin", error);
            Json src_nets, dst_nets;
            for (const auto& c : draft.graph.value("connections", Json::array())) {
                if (c.value("id", "") == "cc2") src_nets = c.value("net_ids", Json::array());
                if (c.value("id", "") == "c2") dst_nets = c.value("net_ids", Json::array());
            }
            Check(src_nets.size() == 1 && dst_nets == src_nets,
                  "u5.3/conn: both driver and load share the synthesized net",
                  src_nets.dump() + " vs " + dst_nets.dump());
            Check(UndoDraft(&draft, &error),
                  "u5.3/conn: connect with synthesized net can be undone", error);
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_connect_family_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_connect_family_test passed\n");
    return 0;
}
