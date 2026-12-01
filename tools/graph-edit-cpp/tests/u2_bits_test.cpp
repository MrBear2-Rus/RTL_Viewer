// U4.3: bit-level relations.  Offsets, directions, truncation, concatenation,
// repetition, constants, aliases, fanout and the scope of a replacement.
#include <cstdio>
#include <string>

#include "graph_edit/u2_bits.h"

using sigflow::graph_edit::Aliases;
using sigflow::graph_edit::BitRange;
using sigflow::graph_edit::Concatenate;
using sigflow::graph_edit::ConstantBit;
using sigflow::graph_edit::Fanout;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::MapBits;
using sigflow::graph_edit::Repeat;
using sigflow::graph_edit::ReplacementScope;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", 8}};
}

Json Conn(const std::string& id, const std::string& owner, const std::string& pin,
          const std::string& direction, std::initializer_list<std::string> nets) {
    Json ids = Json::array();
    for (const auto& net : nets) ids.push_back(net);
    return {{"id", id}, {"parent", "dtop"}, {"owner", owner}, {"pin", pin},
            {"direction", direction}, {"net_ids", ids}};
}

// top: `bus` feeds two consumers, and `alias_a`/`alias_b` are two names on one
// connection (an alias).
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array()}}})},
                  {"ports", Json::array()},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u1"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}},
                                             {{"id", "i2"}, {"name", "u2"},
                                              {"parent", "dtop"},
                                              {"module_ref", "inv"}}})},
                  {"cells", Json::array()},
                  {"nets", Json::array({Net("nbus", "bus"), Net("nalias_a", "alias_a"),
                                        Net("nalias_b", "alias_b")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "i1", "a", "input", {"nbus"}));
    graph["connections"].push_back(Conn("c2", "i2", "a", "input", {"nbus"}));
    graph["connections"].push_back(Conn("c3", "i1", "y", "output", {"nbus"}));
    graph["connections"].push_back(Conn("c4", "i2", "y", "output",
                                        {"nalias_a", "nalias_b"}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) range arithmetic: descending and ascending walks.
        {
            const BitRange down{"bus", 7, 0, false};
            const BitRange up{"bus", 0, 7, true};
            Check(down.Width() == 8 && up.Width() == 8,
                  "u4.3/bits: both directions are eight bits wide");
            Check(down.BitAt(0) == 7 && down.BitAt(7) == 0,
                  "u4.3/bits: a descending range walks down from msb");
            Check(up.BitAt(0) == 0 && up.BitAt(7) == 7,
                  "u4.3/bits: an ascending range walks up from msb");
        }
        // (b) a mapping keeps the offset; a width mismatch is reported, not silent.
        {
            const BitRange source{"a", 7, 0, false};
            const BitRange dest{"b", 11, 4, false};
            const Json mapped = MapBits(source, dest);
            Check(mapped.value("ok", false), "u4.3/bits: equal widths map",
                  mapped.dump().substr(0, 160));
            Check(mapped["pairs"][0].value("dest", -1) == 11,
                  "u4.3/bits: the destination keeps its non-zero offset",
                  mapped["pairs"][0].dump());
            const BitRange narrow{"c", 3, 0, false};
            const Json truncated = MapBits(source, narrow);
            Check(truncated.value("truncated", -1) == 4,
                  "u4.3/bits: a narrower destination reports truncation",
                  truncated.dump().substr(0, 200));
            const BitRange wide{"d", 15, 0, false};
            const Json extended = MapBits(source, wide, "sign");
            Check(extended.value("extended", -1) == 8 &&
                      extended.value("padding", "") == "sign",
                  "u4.3/bits: a wider destination reports extension and its padding",
                  extended.dump().substr(0, 240));
            Check(extended["padding_bits"].size() == 8,
                  "u4.3/bits: the padding bits are listed explicitly",
                  extended["padding_bits"].dump());
        }
        // (c) concatenation keeps its declared order and total width.
        {
            const Json concat = Concatenate({BitRange{"hi", 3, 0, false},
                                             BitRange{"lo", 1, 0, false}});
            Check(concat.value("ok", false) && concat.value("width", 0) == 6,
                  "u4.3/bits: the concatenation sums the widths",
                  concat.dump().substr(0, 200));
            Check(concat["parts"][0].value("position", -1) == 0 &&
                      concat["parts"][1].value("position", -1) == 4,
                  "u4.3/bits: the first part is the most significant",
                  concat["parts"].dump());
            Check(Concatenate({}).value("refusal", Json::object())
                      .value("code", "") == "bits.empty_concat",
                  "u4.3/bits: an empty concatenation is refused");
        }
        // (d) repetition and constants are recorded as such.
        {
            const Json repeated = Repeat(BitRange{"x", 3, 0, false}, 3);
            Check(repeated.value("width", 0) == 12 && repeated.value("repeated", false),
                  "u4.3/bits: three copies of four bits are twelve",
                  repeated.dump().substr(0, 200));
            Check(Repeat(BitRange{"x", 3, 0, false}, 0).value("ok", true) == false,
                  "u4.3/bits: a zero repetition is refused");
            const Json constant = ConstantBit("1'b0", -1, "0");
            Check(constant.value("constant", false) &&
                      constant.value("value", "") == "0",
                  "u4.3/bits: a constant bit is a constant", constant.dump());
            Check(ConstantBit("x", 0, "2").value("ok", true) == false,
                  "u4.3/bits: an invalid constant value is refused");
        }
        // (e) aliases are two names over one connection.
        {
            const Json graph = Graph();
            const Json aliases = Aliases(graph, "top");
            Check(aliases.value("ok", false), "u4.3/bits: alias detection runs",
                  aliases.dump().substr(0, 160));
            Check(aliases["counts"].value("aliases", -1) == 1,
                  "u4.3/bits: the two-name connection is one alias",
                  aliases["aliases"].dump());
            const Json& alias = aliases["aliases"][0];
            Check((alias.value("a", "") == "alias_a" &&
                   alias.value("b", "") == "alias_b") ||
                      (alias.value("a", "") == "alias_b" &&
                       alias.value("b", "") == "alias_a"),
                  "u4.3/bits: the alias names both nets", alias.dump());
        }
        // (f) fanout counts the loaders, not the drivers.
        {
            const Json graph = Graph();
            const Json fanout = Fanout(graph, "top", "bus");
            Check(fanout.value("ok", false) && fanout.value("loaders", -1) == 2,
                  "u4.3/bits: two consumers are two loads",
                  fanout.dump());
            Check(fanout.value("multi_fanout", false),
                  "u4.3/bits: two loads is a multi-fanout net");
        }
        // (g) whole-net versus single-branch scope.
        {
            const Json graph = Graph();
            const Json wide = ReplacementScope(graph, "top", "bus", "whole-net");
            Check(wide.value("ok", false) && wide["counts"].value("sites", -1) == 3,
                  "u4.3/bits: a whole-net replacement touches every use-site",
                  wide["sites"].dump());
            const Json one = ReplacementScope(graph, "top", "bus", "single-branch",
                                             "i1", "a");
            Check(one.value("ok", false) && one["counts"].value("sites", -1) == 1,
                  "u4.3/bits: a single-branch replacement touches one pin",
                  one["sites"].dump());
            const Json unnamed = ReplacementScope(graph, "top", "bus", "single-branch");
            Check(!unnamed.value("ok", true) &&
                      unnamed["refusal"].value("code", "") == "bits.branch_not_named",
                  "u4.3/bits: a single-branch replacement must name the pin",
                  unnamed["refusal"].dump());
            const Json ghost = ReplacementScope(graph, "top", "bus", "single-branch",
                                                "i2", "zz");
            Check(!ghost.value("ok", true) &&
                      ghost["refusal"].value("code", "") == "bits.no_such_branch",
                  "u4.3/bits: a pin that carries the net elsewhere is refused");
            const Json bad_mode = ReplacementScope(graph, "top", "bus", "sprinkle");
            Check(!bad_mode.value("ok", true) &&
                      bad_mode["refusal"].value("code", "") == "bits.unknown_mode",
                  "u4.3/bits: an unknown mode is refused");
            const Json nodef = Aliases(graph, "ghost");
            Check(!nodef.value("ok", true),
                  "u4.3/bits: an unknown definition is refused");
        }
        // (h) mappings are deterministic.
        {
            const Json first = MapBits(BitRange{"a", 7, 0, false},
                                       BitRange{"b", 7, 0, false});
            const Json second = MapBits(BitRange{"a", 7, 0, false},
                                        BitRange{"b", 7, 0, false});
            Check(first.dump() == second.dump(),
                  "u4.3/bits: two mappings are identical");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_bits_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_bits_test passed\n");
    return 0;
}
