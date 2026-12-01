// U5.1: every canvas object can name itself.  An instance, a pin, a connection and a
// port each get a stable id, a bit range where one applies, and the capability the
// registry gives - not one the UI invented.
#include <cstdio>
#include <string>

#include "graph_edit/u2_reference_object.h"

using sigflow::graph_edit::BuildObjectReference;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ObjectBitRange;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Net(const std::string& id, const std::string& name, int width = 1) {
    return {{"id", id}, {"parent", "dtop"}, {"name", name}, {"width", width},
            {"bits", Json::array({0, 1, 2, 3})}};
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

// top: an $and cell k1 with a 2-bit output, an instance i1, and a port pa.
Json Graph() {
    Json graph = {{"schema", "sigflow.sgraph/1"}, {"version", "v1"}, {"top", "dtop"},
                  {"defs", Json::array({{{"id", "dtop"}, {"name", "top"},
                                         {"ports", Json::array({"pa"})}}})},
                  {"ports", Json::array({{{"id", "pa"}, {"name", "a"},
                                          {"parent", "dtop"}, {"direction", "input"},
                                          {"width", 1}}})},
                  {"instances", Json::array({{{"id", "i1"}, {"name", "u0"},
                                              {"parent", "dtop"},
                                              {"module_ref", "leaf"}}})},
                  {"cells", Json::array({{{"id", "k1"}, {"name", "$and$1"},
                                          {"parent", "dtop"}, {"cell_type", "$and"}},
                                         {{"id", "k2"}, {"name", "$_DFF_P_"},
                                          {"parent", "dtop"},
                                          {"cell_type", "$_DFF_P_"}}})},
                  {"nets", Json::array({Net("na", "a"), Net("nm", "m", 2),
                                        Net("ny", "y", 2)})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("c1", "pa", "a", "input", {"na"}, {0}));
    graph["connections"].push_back(Conn("c2", "i1", "d", "input", {"na"}, {0}));
    graph["connections"].push_back(Conn("c3", "k1", "A", "input", {"na"}, {0}));
    graph["connections"].push_back(
        Conn("c4", "k1", "Y", "output", {"nm", "ny"}, {1, 2}));
    return graph;
}

}  // namespace

int main() {
    try {
        // (a) an instance has a stable id and no bit range of its own.
        {
            const Json ref = BuildObjectReference(Graph(), "top", "instance", "u0", 7);
            Check(ref.value("ok", false), "u5.1/ref: an instance reference is built",
                  ref.dump().substr(0, 200));
            // An instance already has a stable id in the document; the reference keeps
            // it rather than inventing a second identity for the same object.
            Check(ref.value("kind", "") == "instance" &&
                      ref.value("object_id", "") == "i1",
                  "u5.1/ref: the instance keeps its document id");
            Check(!ref.contains("bit_range"),
                  "u5.1/ref: an instance covers no bits");
            Check(ref.value("draft_revision", -1) == 7,
                  "u5.1/ref: the reference carries the revision");
            Check(ref["identity"].value("stable", false),
                  "u5.1/ref: the identity is declared stable");
            // The same object referenced twice yields the same id.
            const Json again = BuildObjectReference(Graph(), "top", "instance", "u0", 9);
            Check(again.value("object_id", "") == ref.value("object_id", ""),
                  "u5.1/ref: the id does not depend on the revision");
        }
        // (b) a pin reference carries its bit range and the registry's capability.
        {
            const Json ref = BuildObjectReference(Graph(), "top", "pin", "k1.Y", 1);
            Check(ref.value("ok", false), "u5.1/ref: a pin reference is built",
                  ref.dump().substr(0, 240));
            Check(ref.contains("bit_range") &&
                      ref["bit_range"].value("width", 0) == 2,
                  "u5.1/ref: the pin reports its two-bit range",
                  ref.value("bit_range", Json::object()).dump());
            Check(ref["capability"].value("cell_type", "") == "$and" &&
                      ref["capability"].value("editable", false),
                  "u5.1/ref: the capability comes from the registry",
                  ref["capability"].dump());
            Check(ref["capability"].value("direction", "") == "output",
                  "u5.1/ref: the pin direction is reported");
            // A techmapped cell's pin is not editable.
            const Json mapped = BuildObjectReference(Graph(), "top", "pin", "k2.D", 1);
            Check(mapped["capability"].value("opaque", false) &&
                      !mapped["capability"].value("editable", true),
                  "u5.1/ref: a mapped cell's pin is opaque",
                  mapped["capability"].dump());
        }
        // (c) a connection reference is its own id and range.
        {
            const Json ref = BuildObjectReference(Graph(), "top", "connection", "c4", 3);
            Check(ref.value("ok", false), "u5.1/ref: a connection reference is built",
                  ref.dump().substr(0, 200));
            Check(ref.value("object_id", "") == "c4",
                  "u5.1/ref: the connection keeps its id");
            Check(ref["bit_range"].value("width", 0) == 2,
                  "u5.1/ref: the connection reports its bits",
                  ref.value("bit_range", Json::object()).dump());
        }
        // (d) a port reference works too.
        {
            const Json ref = BuildObjectReference(Graph(), "top", "port", "a", 0);
            Check(ref.value("ok", false), "u5.1/ref: a port reference is built",
                  ref.dump().substr(0, 160));
            Check(ref["capability"].value("editable", false),
                  "u5.1/ref: a port is editable");
        }
        // (e) refusals are named.
        {
            Check(BuildObjectReference(Graph(), "top", "pin", "nosuchpin", 0)
                          ["refusal"].value("code", "") == "ref.bad_pin_name",
                  "u5.1/ref: a pin reference needs '<owner>.<pin>'");
            Check(BuildObjectReference(Graph(), "top", "instance", "ghost", 0)
                          ["refusal"].value("code", "") == "ref.unknown_object",
                  "u5.1/ref: an unknown instance is refused");
            Check(BuildObjectReference(Graph(), "top", "connection", "nope", 0)
                          ["refusal"].value("code", "") == "ref.unknown_object",
                  "u5.1/ref: an unknown connection is refused");
            Check(BuildObjectReference(Graph(), "top", "widget", "x", 0)
                          ["refusal"].value("code", "") == "ref.bad_kind",
                  "u5.1/ref: an undeclared kind is refused");
            Check(BuildObjectReference(Graph(), "ghost", "instance", "u0", 0)
                          ["refusal"].value("code", "") == "ref.unknown_definition",
                  "u5.1/ref: an unknown definition is refused");
        }
        // (f) the bit range answers on its own, and says when it does not apply.
        {
            const Json range = ObjectBitRange(Graph(), "pin", "k1.Y");
            Check(range.value("ok", false) && range.value("applies", false),
                  "u5.1/ref: the bit range is available alone", range.dump().substr(0, 200));
            const Json none = ObjectBitRange(Graph(), "instance", "u0");
            Check(none.value("applies", false) == false,
                  "u5.1/ref: an instance has no bit range");
            Check(ObjectBitRange(Graph(), "pin", "k1.Z")["refusal"].value("code", "") ==
                      "ref.unknown_object",
                  "u5.1/ref: an unknown pin has no range");
        }
        // (g) two different objects never share an id.
        {
            const Json a = BuildObjectReference(Graph(), "top", "pin", "k1.A", 0);
            const Json b = BuildObjectReference(Graph(), "top", "pin", "k1.Y", 0);
            Check(a.value("object_id", "") != b.value("object_id", ""),
                  "u5.1/ref: different pins have different ids");
            Check(a.value("object_id", "").size() == 32 &&
                      b.value("object_id", "").size() == 32,
                  "u5.1/ref: both ids are digests");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_reference_object_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_reference_object_test passed\n");
    return 0;
}
