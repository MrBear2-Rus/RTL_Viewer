// Intent postconditions on the candidate netlist: what the check saw, and why it
// refused when it did.
#include <cstdio>
#include <string>

#include "graph_edit/u2_post.h"

using sigflow::graph_edit::CheckConnectApplied;
using sigflow::graph_edit::CheckDisconnectApplied;
using sigflow::graph_edit::CheckInstanceApplied;
using sigflow::graph_edit::CheckPortApplied;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::PinBits;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Graph() {
    return {{"schema", "sigflow.sgraph/1"}, {"version", "v2"}, {"top", "dtop"},
            {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                   {"ports", Json::array({"pa", "py"})}}})},
            {"ports", Json::array({{{"id", "pa"}, {"name", "a"}, {"direction", "input"},
                                    {"width", 1}},
                                   {{"id", "py"}, {"name", "y"}, {"direction", "output"},
                                    {"width", 4}}})},
            {"instances", Json::array({{{"id", "i1"}, {"name", "u_reg"},
                                        {"parent", "dtop"}, {"module_ref", "reg4"}},
                                       {{"id", "i2"}, {"name", "u_add"},
                                        {"parent", "dtop"}, {"module_ref", "add4"}}})},
            {"cells", Json::array()},
            {"nets", Json::array()},
            {"connections", Json::array()}};
}

Json Connection(const std::string& owner, const std::string& pin,
                std::initializer_list<std::string> bits) {
    Json list = Json::array();
    for (const auto& bit : bits) list.push_back(bit);
    return {{"owner", owner}, {"pin", pin}, {"parent", "dtop"}, {"bits", list}};
}

}  // namespace

int main() {
    try {
        // (a) a connect that landed: the pin carries exactly the source bits.
        {
            Json graph = Graph();
            graph["connections"].push_back(Connection("i2", "y", {"b0", "b1", "b2", "b3"}));
            graph["connections"].push_back(Connection("i1", "d", {"b0", "b1", "b2", "b3"}));
            const Json result = CheckConnectApplied(graph, "u_reg", "d", "u_add", "y");
            Check(result.value("ok", false), "u5.3/post: a landed connect is proved",
                  result.dump());
            Check(result["bits"].size() == 4,
                  "u5.3/post: the check reports the bits it saw");
        }
        // (b) a connect whose bits differ is refused, and says why.
        {
            Json graph = Graph();
            graph["connections"].push_back(Connection("i2", "y", {"b0", "b1"}));
            graph["connections"].push_back(Connection("i1", "d", {"b2", "b3"}));
            const Json result = CheckConnectApplied(graph, "u_reg", "d", "u_add", "y");
            Check(!result.value("ok", true), "u5.3/post: different bits are refused");
            Check(result.value("code", "") == "post.connect_bits_differ",
                  "u5.3/post: the refusal names the cause",
                  result.value("code", ""));
        }
        // (c) a pin with no bits is an unapplied connect.
        {
            Json graph = Graph();
            graph["connections"].push_back(Connection("i2", "y", {"b0"}));
            const Json result = CheckConnectApplied(graph, "u_reg", "d", "u_add", "y");
            Check(result.value("code", "") == "post.connect_unapplied",
                  "u5.3/post: an empty pin is an unapplied connect",
                  result.value("code", ""));
        }
        // (d) a missing source pin is reported separately from an empty target.
        {
            Json graph = Graph();
            graph["connections"].push_back(Connection("i1", "d", {"b0"}));
            const Json result = CheckConnectApplied(graph, "u_reg", "d", "u_add", "y");
            Check(result.value("code", "") == "post.source_missing",
                  "u5.3/post: a missing source is its own refusal",
                  result.value("code", ""));
        }
        // (e) a disconnect that landed leaves no bits; one that did not is refused.
        {
            Json graph = Graph();
            graph["connections"].push_back(Connection("i1", "d", {}));
            Check(CheckDisconnectApplied(graph, "u_reg", "d").value("ok", false),
                  "u5.3/post: a landed disconnect is proved");
            graph["connections"][0] = Connection("i1", "d", {"b0"});
            const Json still = CheckDisconnectApplied(graph, "u_reg", "d");
            Check(!still.value("ok", true) &&
                      still.value("code", "") == "post.disconnect_unapplied",
                  "u5.3/post: a pin that still carries bits is refused",
                  still.value("code", ""));
        }
        // (f) an added instance is found, with its module checked.
        {
            Json graph = Graph();
            Check(CheckInstanceApplied(graph, "top", "u_reg", "reg4").value("ok", false),
                  "u5.5/post: an added instance is found");
            const Json wrong = CheckInstanceApplied(graph, "top", "u_reg", "add4");
            Check(wrong.value("code", "") == "post.instance_module_differs",
                  "u5.5/post: the wrong module is refused",
                  wrong.value("code", ""));
            const Json missing = CheckInstanceApplied(graph, "top", "u_ghost");
            Check(missing.value("code", "") == "post.instance_missing",
                  "u5.5/post: a missing instance is refused",
                  missing.value("code", ""));
            const Json nodef = CheckInstanceApplied(graph, "ghost", "u_reg");
            Check(nodef.value("code", "") == "post.unknown_definition",
                  "u5.5/post: an unknown definition is refused",
                  nodef.value("code", ""));
        }
        // (g) port postconditions: presence, shape, absence.
        {
            Json graph = Graph();
            Check(CheckPortApplied(graph, "top", "y", true, "output", 4).value("ok", false),
                  "u5.5/post: an existing port with the declared shape is proved");
            const Json wrong_width = CheckPortApplied(graph, "top", "y", true, "output", 8);
            Check(wrong_width.value("code", "") == "post.port_width_differs",
                  "u5.5/post: a width change is refused",
                  wrong_width.value("code", ""));
            const Json wrong_dir = CheckPortApplied(graph, "top", "y", true, "input", 4);
            Check(wrong_dir.value("code", "") == "post.port_direction_differs",
                  "u5.5/post: a direction change is refused",
                  wrong_dir.value("code", ""));
            Check(CheckPortApplied(graph, "top", "ghost", false).value("ok", false),
                  "u5.5/post: an absent port matches a delete");
            const Json still = CheckPortApplied(graph, "top", "y", false);
            Check(still.value("code", "") == "post.port_still_present",
                  "u5.5/post: a port that survived a delete is refused",
                  still.value("code", ""));
        }
        // (h) the bit helper is empty for an unknown owner rather than throwing.
        {
            const Json graph = Graph();
            Check(PinBits(graph, "nobody", "d").empty(),
                  "u5.3/post: an unknown owner yields no bits");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_post_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_post_test passed\n");
    return 0;
}
